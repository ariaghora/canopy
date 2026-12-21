/* canopy runtime: dynamic evaluator for eval(), exec(), and compile() (Step 2a).
 *
 * Plain ISO C11 only: zero compiler extensions, zero external libraries.
 * Structured in four cleanly decoupled stages so Step 2b features (f-strings,
 * comprehensions, generators/yield, match/case, async/await, full code objects)
 * slot in as new token/AST/eval cases without reworking the foundation:
 *   Stage 1: Lexer (indentation stack, implicit line joining, big ints, str/bytes)
 *   Stage 2: Recursive-descent / Pratt Parser -> Typed GC-safe AST
 *   Stage 3: Scope & Symbol Analysis Pass (locals, global, nonlocal, closure cells)
 *   Stage 4: Evaluator directly on Canopy's rt_val runtime + builtins table
 */

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>

/* =========================================================================
 * Stage 0: Forward declarations, Code Object (EvCode), & Diagnostics
 * ========================================================================= */

typedef struct EvNode EvNode;
typedef struct EvScope EvScope;
typedef struct EvCode EvCode;
typedef struct EvFrame EvFrame;
typedef struct EvBC EvBC;

enum {
    EV_MODE_EVAL = 0,
    EV_MODE_EXEC = 1,
    EV_MODE_SINGLE = 2
};

struct EvCode {
    rt_obj hdr;
    const char *filename;
    const char *name;
    const char *qualname;
    int mode;
    int firstlineno;
    EvNode *root;
    EvScope *scope;
};

static char *ev_strndup(const char *s, size_t n)
{
    char *p = (char *)rt_alloc_atomic(n + 1);
    if (n > 0) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static char *ev_strdup(const char *s)
{
    return ev_strndup(s, strlen(s));
}

static _Noreturn void ev_syntax_err(const char *filename, int line, const char *msg)
{
    rt_fail_fmt("SyntaxError", "%s (%s, line %d)", msg, filename ? filename : "<string>", line);
}

static _Noreturn void ev_indent_err(const char *filename, int line, const char *msg)
{
    rt_fail_fmt("IndentationError", "%s (%s, line %d)", msg, filename ? filename : "<string>", line);
}

static _Noreturn void ev_not_impl(const char *what)
{
    rt_fail_fmt("NotImplementedError", "%s", what);
}

static rt_val ev_val_dummy(void)
{
    return rt_val_dummy();
}

/* =========================================================================
 * Stage 1: Lexer
 * ========================================================================= */

typedef enum {
    EV_TOK_EOF = 0,
    EV_TOK_NEWLINE,
    EV_TOK_INDENT,
    EV_TOK_DEDENT,
    EV_TOK_IDENT,
    EV_TOK_INT,
    EV_TOK_FLOAT,
    EV_TOK_STR,
    EV_TOK_BYTES,
    EV_TOK_FSTRING,
    EV_TOK_TSTRING,
    /* Keywords */
    EV_TOK_FALSE,
    EV_TOK_NONE,
    EV_TOK_TRUE,
    EV_TOK_AND,
    EV_TOK_AS,
    EV_TOK_ASSERT,
    EV_TOK_ASYNC,
    EV_TOK_AWAIT,
    EV_TOK_BREAK,
    EV_TOK_CLASS,
    EV_TOK_CONTINUE,
    EV_TOK_DEF,
    EV_TOK_DEL,
    EV_TOK_ELIF,
    EV_TOK_ELSE,
    EV_TOK_EXCEPT,
    EV_TOK_FINALLY,
    EV_TOK_FOR,
    EV_TOK_FROM,
    EV_TOK_GLOBAL,
    EV_TOK_IF,
    EV_TOK_IMPORT,
    EV_TOK_IN,
    EV_TOK_IS,
    EV_TOK_LAMBDA,
    EV_TOK_NONLOCAL,
    EV_TOK_NOT,
    EV_TOK_OR,
    EV_TOK_PASS,
    EV_TOK_RAISE,
    EV_TOK_RETURN,
    EV_TOK_TRY,
    EV_TOK_WHILE,
    EV_TOK_WITH,
    EV_TOK_YIELD,
    /* Delimiters & punctuation */
    EV_TOK_LPAREN,
    EV_TOK_RPAREN,
    EV_TOK_LBRACK,
    EV_TOK_RBRACK,
    EV_TOK_LBRACE,
    EV_TOK_RBRACE,
    EV_TOK_COMMA,
    EV_TOK_COLON,
    EV_TOK_SEMI,
    EV_TOK_DOT,
    EV_TOK_ELLIPSIS,
    EV_TOK_ARROW,
    /* Operators */
    EV_TOK_ASSIGN,
    EV_TOK_WALRUS,
    EV_TOK_PLUS,
    EV_TOK_MINUS,
    EV_TOK_STAR,
    EV_TOK_DSTAR,
    EV_TOK_SLASH,
    EV_TOK_DSLASH,
    EV_TOK_PERCENT,
    EV_TOK_AT,
    EV_TOK_LSHIFT,
    EV_TOK_RSHIFT,
    EV_TOK_AMP,
    EV_TOK_PIPE,
    EV_TOK_CARET,
    EV_TOK_TILDE,
    EV_TOK_EQ,
    EV_TOK_NE,
    EV_TOK_LT,
    EV_TOK_LE,
    EV_TOK_GT,
    EV_TOK_GE,
    /* Augmented assignments */
    EV_TOK_PLUSEQ,
    EV_TOK_MINUSEQ,
    EV_TOK_STAREQ,
    EV_TOK_DSTAREQ,
    EV_TOK_SLASHEQ,
    EV_TOK_DSLASHEQ,
    EV_TOK_PERCENTEQ,
    EV_TOK_ATEQ,
    EV_TOK_AMPEQ,
    EV_TOK_PIPEEQ,
    EV_TOK_CARETEQ,
    EV_TOK_LSHIFTEQ,
    EV_TOK_RSHIFTEQ
} EvTokKind;

typedef struct {
    EvTokKind kind;
    int line;
    int col;
    int end_line;
    int end_col;
    const char *text;   /* NUL-terminated identifier or raw token text */
    size_t len;
    int str_flags;      /* bit 0: raw, bit 1: triple, bit 2: u-prefix */
    rt_val lit;         /* pre-parsed literal for INT, FLOAT, STR, BYTES */
} EvTok;

#define EV_MAX_INDENT 128

typedef struct {
    const char *src;
    size_t len;
    size_t pos;
    int line;
    int col;
    const char *filename;
    int mode;
    int paren_depth;
    int at_bol;
    int indent_stack[EV_MAX_INDENT];
    int indent_top;
    int pending_dedents;
    int emitted_eof_nl;
    EvTok cur;
    EvTok peek_tok;
    int has_peek;
    int last_end_line;
    int last_end_col;
} EvLexer;

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} EvBuf;

static void ev_buf_init(EvBuf *b)
{
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void ev_buf_grow(EvBuf *b, size_t need)
{
    if (b->len + need + 1 <= b->cap) return;
    size_t ncap = b->cap ? b->cap * 2 : 32;
    while (ncap < b->len + need + 1) ncap *= 2;
    char *nd = (char *)rt_alloc_atomic(ncap);
    if (b->len > 0) memcpy(nd, b->data, b->len);
    b->data = nd;
    b->cap = ncap;
}

static void ev_buf_putc(EvBuf *b, char c)
{
    ev_buf_grow(b, 1);
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

static void ev_buf_puts(EvBuf *b, const char *s, size_t n)
{
    ev_buf_grow(b, n);
    if (n > 0) memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void ev_buf_put_utf8(EvBuf *b, uint32_t cp)
{
    if (cp < 0x80) {
        ev_buf_putc(b, (char)cp);
    } else if (cp < 0x800) {
        ev_buf_putc(b, (char)(0xC0 | (cp >> 6)));
        ev_buf_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        ev_buf_putc(b, (char)(0xE0 | (cp >> 12)));
        ev_buf_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        ev_buf_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else {
        ev_buf_putc(b, (char)(0xF0 | (cp >> 18)));
        ev_buf_putc(b, (char)(0x80 | ((cp >> 12) & 0x3F)));
        ev_buf_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        ev_buf_putc(b, (char)(0x80 | (cp & 0x3F)));
    }
}

static int ev_is_ident_start(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
}

static int ev_is_ident_cont(unsigned char c)
{
    return ev_is_ident_start(c) || (c >= '0' && c <= '9');
}

static int ev_hex_val(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static EvTokKind ev_keyword_kind(const char *s, size_t n)
{
    static const struct { const char *kw; size_t len; EvTokKind kind; } kws[] = {
        { "False", 5, EV_TOK_FALSE },
        { "None", 4, EV_TOK_NONE },
        { "True", 4, EV_TOK_TRUE },
        { "and", 3, EV_TOK_AND },
        { "as", 2, EV_TOK_AS },
        { "assert", 6, EV_TOK_ASSERT },
        { "async", 5, EV_TOK_ASYNC },
        { "await", 5, EV_TOK_AWAIT },
        { "break", 5, EV_TOK_BREAK },
        { "class", 5, EV_TOK_CLASS },
        { "continue", 8, EV_TOK_CONTINUE },
        { "def", 3, EV_TOK_DEF },
        { "del", 3, EV_TOK_DEL },
        { "elif", 4, EV_TOK_ELIF },
        { "else", 4, EV_TOK_ELSE },
        { "except", 6, EV_TOK_EXCEPT },
        { "finally", 7, EV_TOK_FINALLY },
        { "for", 3, EV_TOK_FOR },
        { "from", 4, EV_TOK_FROM },
        { "global", 6, EV_TOK_GLOBAL },
        { "if", 2, EV_TOK_IF },
        { "import", 6, EV_TOK_IMPORT },
        { "in", 2, EV_TOK_IN },
        { "is", 2, EV_TOK_IS },
        { "lambda", 6, EV_TOK_LAMBDA },
        { "nonlocal", 8, EV_TOK_NONLOCAL },
        { "not", 3, EV_TOK_NOT },
        { "or", 2, EV_TOK_OR },
        { "pass", 4, EV_TOK_PASS },
        { "raise", 5, EV_TOK_RAISE },
        { "return", 6, EV_TOK_RETURN },
        { "try", 3, EV_TOK_TRY },
        { "while", 5, EV_TOK_WHILE },
        { "with", 4, EV_TOK_WITH },
        { "yield", 5, EV_TOK_YIELD }
    };
    for (size_t i = 0; i < sizeof(kws) / sizeof(kws[0]); i++) {
        if (kws[i].len == n && memcmp(s, kws[i].kw, n) == 0) return kws[i].kind;
    }
    return EV_TOK_IDENT;
}

static char ev_lex_ch(const EvLexer *L)
{
    return L->pos < L->len ? L->src[L->pos] : '\0';
}

static char ev_lex_ch_at(const EvLexer *L, size_t off)
{
    return (L->pos + off) < L->len ? L->src[L->pos + off] : '\0';
}

static char ev_lex_adv(EvLexer *L)
{
    if (L->pos >= L->len) return '\0';
    char c = L->src[L->pos++];
    if (c == '\n') {
        L->line++;
        L->col = 1;
    } else {
        L->col++;
    }
    return c;
}

static rt_val ev_parse_int_radix(const char *digits, size_t len, int base)
{
    if (base == 10) {
        if (len <= 18) {
            int64_t v = 0;
            for (size_t i = 0; i < len; i++) v = v * 10 + (digits[i] - '0');
            return rt_val_int(v);
        }
        return rt_pint_to_val(rt_big_lit((rt_str){ digits, (int64_t)len }));
    }
    /* Fast path for small hex/oct/bin fitting safely in int64 */
    if ((base == 16 && len <= 15) || (base == 8 && len <= 20) || (base == 2 && len <= 62)) {
        int64_t v = 0;
        for (size_t i = 0; i < len; i++) v = v * base + ev_hex_val((unsigned char)digits[i]);
        return rt_val_int(v);
    }
    /* Arbitrary-precision conversion using Canopy's rt_pint arithmetic */
    rt_pint acc = rt_pi(0);
    rt_pint rbase = rt_pi(base);
    for (size_t i = 0; i < len; i++) {
        acc = rt_imul(acc, rbase);
        int d = ev_hex_val((unsigned char)digits[i]);
        if (d > 0) acc = rt_iadd(acc, rt_pi(d));
    }
    return rt_pint_to_val(acc);
}

static EvTok ev_lex_number(EvLexer *L, int line, int col)
{
    EvTok tok;
    memset(&tok, 0, sizeof tok);
    tok.line = line;
    tok.col = col;

    EvBuf digits;
    ev_buf_init(&digits);

    if (ev_lex_ch(L) == '0' && (ev_lex_ch_at(L, 1) == 'x' || ev_lex_ch_at(L, 1) == 'X' ||
                                 ev_lex_ch_at(L, 1) == 'o' || ev_lex_ch_at(L, 1) == 'O' ||
                                 ev_lex_ch_at(L, 1) == 'b' || ev_lex_ch_at(L, 1) == 'B')) {
        ev_lex_adv(L);
        char pfx = ev_lex_adv(L);
        int base = (pfx == 'x' || pfx == 'X') ? 16 : (pfx == 'o' || pfx == 'O') ? 8 : 2;
        int prev_us = 0;
        if (ev_lex_ch(L) == '_') { ev_lex_adv(L); prev_us = 1; }
        while (L->pos < L->len) {
            char c = ev_lex_ch(L);
            if (c == '_') {
                if (prev_us) ev_syntax_err(L->filename, line, "invalid decimal literal");
                prev_us = 1;
                ev_lex_adv(L);
                continue;
            }
            int d = ev_hex_val((unsigned char)c);
            if (d < 0 || d >= base) break;
            prev_us = 0;
            ev_buf_putc(&digits, c);
            ev_lex_adv(L);
        }
        if (digits.len == 0 || prev_us) {
            ev_syntax_err(L->filename, line, base == 16 ? "invalid hexadecimal literal" :
                          base == 8 ? "invalid octal literal" : "invalid binary literal");
        }
        if (ev_is_ident_cont((unsigned char)ev_lex_ch(L))) {
            ev_syntax_err(L->filename, line, "invalid syntax");
        }
        tok.kind = EV_TOK_INT;
        tok.lit = ev_parse_int_radix(digits.data, digits.len, base);
        return tok;
    }

    int is_float = 0;
    int prev_us = 0;
    int starts_zero = (ev_lex_ch(L) == '0');
    int saw_nonzero = 0;

    while (L->pos < L->len) {
        char c = ev_lex_ch(L);
        if (c == '_') {
            if (digits.len == 0 || prev_us) ev_syntax_err(L->filename, line, "invalid decimal literal");
            prev_us = 1;
            ev_lex_adv(L);
            continue;
        }
        if (c >= '0' && c <= '9') {
            if (c != '0') saw_nonzero = 1;
            prev_us = 0;
            ev_buf_putc(&digits, c);
            ev_lex_adv(L);
            continue;
        }
        break;
    }
    if (prev_us) ev_syntax_err(L->filename, line, "invalid decimal literal");

    if (ev_lex_ch(L) == '.') {
        is_float = 1;
        ev_buf_putc(&digits, ev_lex_adv(L));
        prev_us = 0;
        int frac_cnt = 0;
        while (L->pos < L->len) {
            char c = ev_lex_ch(L);
            if (c == '_') {
                if (frac_cnt == 0 || prev_us) ev_syntax_err(L->filename, line, "invalid decimal literal");
                prev_us = 1;
                ev_lex_adv(L);
                continue;
            }
            if (c >= '0' && c <= '9') {
                prev_us = 0;
                frac_cnt++;
                ev_buf_putc(&digits, c);
                ev_lex_adv(L);
                continue;
            }
            break;
        }
        if (prev_us) ev_syntax_err(L->filename, line, "invalid decimal literal");
    }

    if (ev_lex_ch(L) == 'e' || ev_lex_ch(L) == 'E') {
        is_float = 1;
        ev_buf_putc(&digits, ev_lex_adv(L));
        if (ev_lex_ch(L) == '+' || ev_lex_ch(L) == '-') {
            ev_buf_putc(&digits, ev_lex_adv(L));
        }
        int exp_cnt = 0;
        prev_us = 0;
        while (L->pos < L->len) {
            char c = ev_lex_ch(L);
            if (c == '_') {
                if (exp_cnt == 0 || prev_us) ev_syntax_err(L->filename, line, "invalid decimal literal");
                prev_us = 1;
                ev_lex_adv(L);
                continue;
            }
            if (c >= '0' && c <= '9') {
                prev_us = 0;
                exp_cnt++;
                ev_buf_putc(&digits, c);
                ev_lex_adv(L);
                continue;
            }
            break;
        }
        if (exp_cnt == 0 || prev_us) ev_syntax_err(L->filename, line, "invalid decimal literal");
    }

    int is_imag = 0;
    if (ev_lex_ch(L) == 'j' || ev_lex_ch(L) == 'J') {
        ev_lex_adv(L);
        is_imag = 1;
    }

    if (ev_is_ident_start((unsigned char)ev_lex_ch(L))) {
        ev_syntax_err(L->filename, line, "invalid decimal literal");
    }

    if (is_imag) {
        tok.kind = EV_TOK_FLOAT;
        char *endp = NULL;
        double dv = strtod(digits.data, &endp);
        tok.lit = rt_val_complex(0.0, dv);
    } else if (!is_float) {
        if (starts_zero && digits.len > 1 && saw_nonzero) {
            ev_syntax_err(L->filename, line, "leading zeros in decimal integer literals are not permitted; use an 0o prefix for octal integers");
        }
        tok.kind = EV_TOK_INT;
        tok.lit = ev_parse_int_radix(digits.data, digits.len, 10);
    } else {
        tok.kind = EV_TOK_FLOAT;
        char *endp = NULL;
        double dv = strtod(digits.data, &endp);
        tok.lit = rt_val_float(dv);
    }
    return tok;
}

static void ev_lex_skip_fstr_body(EvLexer *L, int start_line, char q, int triple, int in_spec);

static void ev_lex_skip_plain_str(EvLexer *L, int start_line)
{
    char q = ev_lex_adv(L);
    int triple = 0;
    if (ev_lex_ch(L) == q && ev_lex_ch_at(L, 1) == q) {
        ev_lex_adv(L);
        ev_lex_adv(L);
        triple = 1;
    }
    while (L->pos < L->len) {
        char c = ev_lex_ch(L);
        if (c == q) {
            if (!triple) { ev_lex_adv(L); return; }
            if (ev_lex_ch_at(L, 1) == q && ev_lex_ch_at(L, 2) == q) {
                ev_lex_adv(L); ev_lex_adv(L); ev_lex_adv(L);
                return;
            }
        }
        if (c == '\n' && !triple) ev_syntax_err(L->filename, start_line, "unterminated string literal");
        if (c == '\\') {
            ev_lex_adv(L);
            if (L->pos >= L->len) ev_syntax_err(L->filename, start_line, "unterminated string literal");
            ev_lex_adv(L);
            continue;
        }
        ev_lex_adv(L);
    }
    ev_syntax_err(L->filename, start_line, triple ? "unterminated triple-quoted string literal" : "unterminated string literal");
}

static void ev_lex_skip_fstr_expr(EvLexer *L, int start_line, char outer_q, int outer_triple)
{
    rt_nest_enter();
    int depth = 0;
    while (L->pos < L->len) {
        char c = ev_lex_ch(L);
        if (c == '#') {
            while (L->pos < L->len && ev_lex_ch(L) != '\n') ev_lex_adv(L);
            continue;
        }
        if (c == '\'' || c == '"') {
            ev_lex_skip_plain_str(L, L->line);
            continue;
        }
        if (ev_is_ident_start((unsigned char)c)) {
            char c1 = ev_lex_ch_at(L, 1);
            char c2 = ev_lex_ch_at(L, 2);
            if ((c == 'f' || c == 'F') && (c1 == '\'' || c1 == '"')) {
                ev_lex_adv(L);
                char nq = ev_lex_adv(L);
                int nt = 0;
                if (ev_lex_ch(L) == nq && ev_lex_ch_at(L, 1) == nq) {
                    ev_lex_adv(L); ev_lex_adv(L); nt = 1;
                }
                ev_lex_skip_fstr_body(L, L->line, nq, nt, 0);
                continue;
            }
            if ((c == 'r' || c == 'R' || c == 'b' || c == 'B' || c == 'u' || c == 'U') &&
                (c1 == '\'' || c1 == '"')) {
                ev_lex_adv(L);
                ev_lex_skip_plain_str(L, L->line);
                continue;
            }
            if (c2 == '\'' || c2 == '"') {
                char lc0 = (char)tolower((unsigned char)c);
                char lc1 = (char)tolower((unsigned char)c1);
                if ((lc0 == 'r' && lc1 == 'f') || (lc0 == 'f' && lc1 == 'r')) {
                    ev_lex_adv(L); ev_lex_adv(L);
                    char nq = ev_lex_adv(L);
                    int nt = 0;
                    if (ev_lex_ch(L) == nq && ev_lex_ch_at(L, 1) == nq) {
                        ev_lex_adv(L); ev_lex_adv(L); nt = 1;
                    }
                    ev_lex_skip_fstr_body(L, L->line, nq, nt, 0);
                    continue;
                }
                if ((lc0 == 'r' && lc1 == 'b') || (lc0 == 'b' && lc1 == 'r')) {
                    ev_lex_adv(L); ev_lex_adv(L);
                    ev_lex_skip_plain_str(L, L->line);
                    continue;
                }
            }
            while (L->pos < L->len && ev_is_ident_cont((unsigned char)ev_lex_ch(L))) ev_lex_adv(L);
            continue;
        }
        if (c == '(' || c == '[' || c == '{') {
            depth++;
            ev_lex_adv(L);
            continue;
        }
        if (c == ')' || c == ']') {
            if (depth > 0) depth--;
            ev_lex_adv(L);
            continue;
        }
        if (c == '}') {
            if (depth == 0) {
                rt_nest_leave();
                return;
            }
            depth--;
            ev_lex_adv(L);
            continue;
        }
        if (c == ':' && depth == 0) {
            ev_lex_adv(L);
            ev_lex_skip_fstr_body(L, start_line, outer_q, outer_triple, 1);
            rt_nest_leave();
            return;
        }
        ev_lex_adv(L);
    }
    rt_nest_leave();
    ev_syntax_err(L->filename, start_line, "f-string: expecting '}'");
}

static void ev_lex_skip_fstr_body(EvLexer *L, int start_line, char q, int triple, int in_spec)
{
    rt_nest_enter();
    while (L->pos < L->len) {
        char c = ev_lex_ch(L);
        if (in_spec && c == '}') {
            rt_nest_leave();
            return;
        }
        if (c == q) {
            if (!triple) {
                if (in_spec) {
                    rt_nest_leave();
                    ev_syntax_err(L->filename, start_line, "unterminated string literal");
                }
                ev_lex_adv(L);
                rt_nest_leave();
                return;
            }
            if (ev_lex_ch_at(L, 1) == q && ev_lex_ch_at(L, 2) == q) {
                if (in_spec) {
                    rt_nest_leave();
                    ev_syntax_err(L->filename, start_line, "unterminated triple-quoted string literal");
                }
                ev_lex_adv(L); ev_lex_adv(L); ev_lex_adv(L);
                rt_nest_leave();
                return;
            }
        }
        if (c == '\n' && !triple) {
            rt_nest_leave();
            ev_syntax_err(L->filename, start_line, "unterminated string literal");
        }
        if (c == '\\') {
            ev_lex_adv(L);
            if (L->pos >= L->len) {
                rt_nest_leave();
                ev_syntax_err(L->filename, start_line, "unterminated string literal");
            }
            ev_lex_adv(L);
            continue;
        }
        if (c == '{') {
            if (!in_spec && ev_lex_ch_at(L, 1) == '{') {
                ev_lex_adv(L); ev_lex_adv(L);
                continue;
            }
            ev_lex_adv(L);
            ev_lex_skip_fstr_expr(L, start_line, q, triple);
            if (ev_lex_ch(L) != '}') {
                rt_nest_leave();
                ev_syntax_err(L->filename, start_line, "f-string: expecting '}'");
            }
            ev_lex_adv(L);
            continue;
        }
        if (c == '}' && !in_spec) {
            if (ev_lex_ch_at(L, 1) == '}') {
                ev_lex_adv(L); ev_lex_adv(L);
                continue;
            }
            ev_lex_adv(L);
            continue;
        }
        ev_lex_adv(L);
    }
    rt_nest_leave();
    ev_syntax_err(L->filename, start_line, triple ? "unterminated triple-quoted string literal" : "unterminated string literal");
}

static void ev_decode_str_escapes(const char *src, size_t len, int is_raw, int is_bytes, const char *filename, int line, EvBuf *buf)
{
    size_t i = 0;
    while (i < len) {
        char c = src[i];
        if (c == '\\') {
            i++;
            if (i >= len) {
                ev_buf_putc(buf, '\\');
                break;
            }
            char nc = src[i++];
            if (is_raw) {
                ev_buf_putc(buf, '\\');
                ev_buf_putc(buf, nc);
                continue;
            }
            switch (nc) {
            case '\n': break;
            case '\\': ev_buf_putc(buf, '\\'); break;
            case '\'': ev_buf_putc(buf, '\''); break;
            case '"':  ev_buf_putc(buf, '"'); break;
            case 'a':  ev_buf_putc(buf, '\a'); break;
            case 'b':  ev_buf_putc(buf, '\b'); break;
            case 'f':  ev_buf_putc(buf, '\f'); break;
            case 'n':  ev_buf_putc(buf, '\n'); break;
            case 'r':  ev_buf_putc(buf, '\r'); break;
            case 't':  ev_buf_putc(buf, '\t'); break;
            case 'v':  ev_buf_putc(buf, '\v'); break;
            case '0': case '1': case '2': case '3':
            case '4': case '5': case '6': case '7': {
                int val = nc - '0';
                for (int k = 0; k < 2 && i < len; k++) {
                    char oc = src[i];
                    if (oc >= '0' && oc <= '7') {
                        val = val * 8 + (oc - '0');
                        i++;
                    } else {
                        break;
                    }
                }
                if (is_bytes) ev_buf_putc(buf, (char)(val & 0xFF));
                else ev_buf_put_utf8(buf, (uint32_t)(val & 0xFF));
                break;
            }
            case 'x': {
                int h1 = (i < len) ? ev_hex_val((unsigned char)src[i]) : -1;
                int h2 = (h1 >= 0 && i + 1 < len) ? ev_hex_val((unsigned char)src[i + 1]) : -1;
                if (h1 < 0 || h2 < 0) ev_syntax_err(filename, line, "(unicode error) truncated \\xXX escape");
                i += 2;
                uint32_t val = (uint32_t)((h1 << 4) | h2);
                if (is_bytes) ev_buf_putc(buf, (char)val);
                else ev_buf_put_utf8(buf, val);
                break;
            }
            case 'u':
            case 'U': {
                if (is_bytes) {
                    ev_buf_putc(buf, '\\');
                    ev_buf_putc(buf, nc);
                    break;
                }
                int nd = (nc == 'u') ? 4 : 8;
                uint32_t cp = 0;
                for (int k = 0; k < nd; k++) {
                    int hv = (i < len) ? ev_hex_val((unsigned char)src[i]) : -1;
                    if (hv < 0) ev_syntax_err(filename, line, "(unicode error) truncated \\uXXXX escape");
                    cp = (cp << 4) | (uint32_t)hv;
                    i++;
                }
                if (cp > 0x10FFFFu) ev_syntax_err(filename, line, "(unicode error) illegal Unicode character");
                ev_buf_put_utf8(buf, cp);
                break;
            }
            default:
                ev_buf_putc(buf, '\\');
                ev_buf_putc(buf, nc);
                break;
            }
            continue;
        }
        ev_buf_putc(buf, src[i++]);
    }
}

static EvTok ev_lex_string(EvLexer *L, int line, int col, int is_raw, int is_bytes, int is_fstr, int is_u)
{
    EvTok tok;
    memset(&tok, 0, sizeof tok);
    tok.line = line;
    tok.col = col;

    char q = ev_lex_adv(L);
    int triple = 0;
    if (ev_lex_ch(L) == q && ev_lex_ch_at(L, 1) == q) {
        ev_lex_adv(L);
        ev_lex_adv(L);
        triple = 1;
    }

    if (is_fstr) {
        size_t body_start = L->pos;
        ev_lex_skip_fstr_body(L, line, q, triple, 0);
        size_t qlen = triple ? 3 : 1;
        size_t body_len = (L->pos >= body_start + qlen) ? (L->pos - qlen - body_start) : 0;
        tok.kind = (is_fstr == 2) ? EV_TOK_TSTRING : EV_TOK_FSTRING;
        tok.text = body_len > 0 ? ev_strndup(L->src + body_start, body_len) : "";
        tok.len = body_len;
        tok.str_flags = (is_raw ? 1 : 0) | (triple ? 2 : 0);
        return tok;
    }

    size_t body_start = L->pos;
    while (L->pos < L->len) {
        char c = ev_lex_ch(L);
        if (c == q) {
            if (!triple) {
                size_t raw_len = L->pos - body_start;
                ev_lex_adv(L);
                EvBuf buf;
                ev_buf_init(&buf);
                ev_decode_str_escapes(L->src + body_start, raw_len, is_raw, is_bytes, L->filename, line, &buf);
                const char *cp = buf.len > 0 ? ev_strndup(buf.data, buf.len) : "";
                tok.kind = is_bytes ? EV_TOK_BYTES : EV_TOK_STR;
                tok.lit = is_bytes ? rt_bytes_lit(cp, (int64_t)buf.len) : rt_val_str((rt_str){ cp, (int64_t)buf.len });
                tok.text = cp;
                tok.len = buf.len;
                tok.str_flags = (is_raw ? 1 : 0) | (is_u ? 4 : 0);
                return tok;
            }
            if (ev_lex_ch_at(L, 1) == q && ev_lex_ch_at(L, 2) == q) {
                size_t raw_len = L->pos - body_start;
                ev_lex_adv(L); ev_lex_adv(L); ev_lex_adv(L);
                EvBuf buf;
                ev_buf_init(&buf);
                ev_decode_str_escapes(L->src + body_start, raw_len, is_raw, is_bytes, L->filename, line, &buf);
                const char *cp = buf.len > 0 ? ev_strndup(buf.data, buf.len) : "";
                tok.kind = is_bytes ? EV_TOK_BYTES : EV_TOK_STR;
                tok.lit = is_bytes ? rt_bytes_lit(cp, (int64_t)buf.len) : rt_val_str((rt_str){ cp, (int64_t)buf.len });
                tok.text = cp;
                tok.len = buf.len;
                tok.str_flags = (is_raw ? 1 : 0) | 2 | (is_u ? 4 : 0);
                return tok;
            }
        }
        if (c == '\n' && !triple) {
            ev_syntax_err(L->filename, line, "unterminated string literal");
        }
        if (is_bytes && (unsigned char)c >= 0x80) {
            ev_syntax_err(L->filename, L->line, "bytes can only contain ASCII literal characters");
        }
        if (c == '\\') {
            ev_lex_adv(L);
            if (L->pos >= L->len) ev_syntax_err(L->filename, line, "unterminated string literal");
            ev_lex_adv(L);
            continue;
        }
        ev_lex_adv(L);
    }
    ev_syntax_err(L->filename, line, triple ? "unterminated triple-quoted string literal" : "unterminated string literal");
}

static EvTok ev_lex_next_raw(EvLexer *L)
{
    EvTok tok;
    memset(&tok, 0, sizeof tok);

    if (L->pending_dedents > 0) {
        L->pending_dedents--;
        tok.kind = EV_TOK_DEDENT;
        tok.line = L->line;
        tok.col = L->col;
        return tok;
    }

    for (;;) {
        /* Handle indentation at beginning of logical line (outside parens, not in eval mode) */
        if (L->at_bol && L->paren_depth == 0) {
            int indent = 0;
            size_t saved_pos = L->pos;
            int saved_col = L->col;
            while (L->pos < L->len) {
                char c = ev_lex_ch(L);
                if (c == ' ') { indent++; ev_lex_adv(L); }
                else if (c == '\t') { indent = (indent / 8 + 1) * 8; ev_lex_adv(L); }
                else if (c == '\f') { indent = 0; ev_lex_adv(L); }
                else break;
            }
            char c = ev_lex_ch(L);
            if (c == '#') {
                while (L->pos < L->len && ev_lex_ch(L) != '\n') ev_lex_adv(L);
                c = ev_lex_ch(L);
            }
            if (c == '\n') {
                ev_lex_adv(L);
                continue;
            }
            if (c == '\0') {
                if (L->indent_top > 0) {
                    L->indent_top--;
                    tok.kind = EV_TOK_DEDENT;
                    tok.line = L->line;
                    tok.col = L->col;
                    return tok;
                }
                tok.kind = EV_TOK_EOF;
                tok.line = L->line;
                tok.col = L->col;
                return tok;
            }
            L->at_bol = 0;
            if (L->mode != EV_MODE_EVAL) {
                int cur_indent = L->indent_stack[L->indent_top];
                if (indent > cur_indent) {
                    if (L->indent_top + 1 >= EV_MAX_INDENT) {
                        ev_indent_err(L->filename, L->line, "too many levels of indentation");
                    }
                    L->indent_stack[++L->indent_top] = indent;
                    tok.kind = EV_TOK_INDENT;
                    tok.line = L->line;
                    tok.col = saved_col;
                    return tok;
                } else if (indent < cur_indent) {
                    int pops = 0;
                    while (L->indent_top > 0 && L->indent_stack[L->indent_top] > indent) {
                        L->indent_top--;
                        pops++;
                    }
                    if (L->indent_stack[L->indent_top] != indent) {
                        ev_indent_err(L->filename, L->line, "unindent does not match any outer indentation level");
                    }
                    L->pending_dedents = pops - 1;
                    tok.kind = EV_TOK_DEDENT;
                    tok.line = L->line;
                    tok.col = saved_col;
                    return tok;
                }
            }
            (void)saved_pos;
        }

        /* Skip horizontal whitespace and line continuations */
        while (L->pos < L->len) {
            char c = ev_lex_ch(L);
            if (c == ' ' || c == '\t' || c == '\f') {
                ev_lex_adv(L);
                continue;
            }
            if (c == '\\') {
                if (ev_lex_ch_at(L, 1) == '\n') {
                    ev_lex_adv(L);
                    ev_lex_adv(L);
                    continue;
                }
                ev_syntax_err(L->filename, L->line, "unexpected character after line continuation character");
            }
            if (c == '#') {
                while (L->pos < L->len && ev_lex_ch(L) != '\n') ev_lex_adv(L);
                continue;
            }
            if (c == '\n' && L->paren_depth > 0) {
                ev_lex_adv(L);
                continue;
            }
            break;
        }

        if (L->pos >= L->len) {
            if (!L->at_bol && !L->emitted_eof_nl && L->mode != EV_MODE_EVAL) {
                L->emitted_eof_nl = 1;
                L->at_bol = 1;
                tok.kind = EV_TOK_NEWLINE;
                tok.line = L->line;
                tok.col = L->col;
                return tok;
            }
            if (L->indent_top > 0) {
                L->indent_top--;
                tok.kind = EV_TOK_DEDENT;
                tok.line = L->line;
                tok.col = L->col;
                return tok;
            }
            tok.kind = EV_TOK_EOF;
            tok.line = L->line;
            tok.col = L->col;
            return tok;
        }

        int line = L->line;
        int col = L->col;
        char c = ev_lex_ch(L);

        if (c == '\n') {
            ev_lex_adv(L);
            L->at_bol = 1;
            if (L->mode == EV_MODE_EVAL) continue;
            tok.kind = EV_TOK_NEWLINE;
            tok.line = line;
            tok.col = col;
            return tok;
        }

        /* String literal (plain) */
        if (c == '\'' || c == '"') {
            return ev_lex_string(L, line, col, 0, 0, 0, 0);
        }

        /* String prefix + quote or identifier */
        if (ev_is_ident_start((unsigned char)c)) {
            /* Check 1-char or 2-char string prefix followed by quote */
            char c1 = ev_lex_ch_at(L, 1);
            char c2 = ev_lex_ch_at(L, 2);
            if ((c == 'r' || c == 'R' || c == 'b' || c == 'B' || c == 'u' || c == 'U' || c == 'f' || c == 'F' || c == 't' || c == 'T') &&
                (c1 == '\'' || c1 == '"')) {
                ev_lex_adv(L);
                return ev_lex_string(L, line, col,
                    (c == 'r' || c == 'R'),
                    (c == 'b' || c == 'B'),
                    (c == 't' || c == 'T') ? 2 : (c == 'f' || c == 'F') ? 1 : 0,
                    (c == 'u' || c == 'U'));
            }
            if (c2 == '\'' || c2 == '"') {
                char lc0 = (char)tolower((unsigned char)c);
                char lc1 = (char)tolower((unsigned char)c1);
                if ((lc0 == 'r' && lc1 == 'b') || (lc0 == 'b' && lc1 == 'r')) {
                    ev_lex_adv(L);
                    ev_lex_adv(L);
                    return ev_lex_string(L, line, col, 1, 1, 0, 0);
                }
                if ((lc0 == 'r' && lc1 == 'f') || (lc0 == 'f' && lc1 == 'r')) {
                    ev_lex_adv(L);
                    ev_lex_adv(L);
                    return ev_lex_string(L, line, col, 1, 0, 1, 0);
                }
                if ((lc0 == 'r' && lc1 == 't') || (lc0 == 't' && lc1 == 'r')) {
                    ev_lex_adv(L);
                    ev_lex_adv(L);
                    return ev_lex_string(L, line, col, 1, 0, 2, 0);
                }
            }

            size_t start = L->pos;
            while (L->pos < L->len && ev_is_ident_cont((unsigned char)ev_lex_ch(L))) {
                ev_lex_adv(L);
            }
            size_t n = L->pos - start;
            tok.kind = ev_keyword_kind(L->src + start, n);
            tok.text = ev_strndup(L->src + start, n);
            tok.len = n;
            tok.line = line;
            tok.col = col;
            return tok;
        }

        /* Number literal (or .digit float) */
        if ((c >= '0' && c <= '9') || (c == '.' && ev_lex_ch_at(L, 1) >= '0' && ev_lex_ch_at(L, 1) <= '9')) {
            return ev_lex_number(L, line, col);
        }

        /* Operators and delimiters */
        tok.line = line;
        tok.col = col;
        char c1 = ev_lex_ch_at(L, 1);
        char c2 = ev_lex_ch_at(L, 2);

        if (c == '.' && c1 == '.' && c2 == '.') {
            ev_lex_adv(L); ev_lex_adv(L); ev_lex_adv(L);
            tok.kind = EV_TOK_ELLIPSIS;
            return tok;
        }
        if (c == '*' && c1 == '*' && c2 == '=') {
            ev_lex_adv(L); ev_lex_adv(L); ev_lex_adv(L);
            tok.kind = EV_TOK_DSTAREQ;
            return tok;
        }
        if (c == '/' && c1 == '/' && c2 == '=') {
            ev_lex_adv(L); ev_lex_adv(L); ev_lex_adv(L);
            tok.kind = EV_TOK_DSLASHEQ;
            return tok;
        }
        if (c == '<' && c1 == '<' && c2 == '=') {
            ev_lex_adv(L); ev_lex_adv(L); ev_lex_adv(L);
            tok.kind = EV_TOK_LSHIFTEQ;
            return tok;
        }
        if (c == '>' && c1 == '>' && c2 == '=') {
            ev_lex_adv(L); ev_lex_adv(L); ev_lex_adv(L);
            tok.kind = EV_TOK_RSHIFTEQ;
            return tok;
        }

        /* Two-character operators */
        if (c == '*' && c1 == '*') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_DSTAR; return tok; }
        if (c == '/' && c1 == '/') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_DSLASH; return tok; }
        if (c == '<' && c1 == '<') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_LSHIFT; return tok; }
        if (c == '>' && c1 == '>') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_RSHIFT; return tok; }
        if (c == '=' && c1 == '=') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_EQ; return tok; }
        if (c == '!' && c1 == '=') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_NE; return tok; }
        if (c == '<' && c1 == '=') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_LE; return tok; }
        if (c == '>' && c1 == '=') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_GE; return tok; }
        if (c == ':' && c1 == '=') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_WALRUS; return tok; }
        if (c == '-' && c1 == '>') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_ARROW; return tok; }
        if (c == '+' && c1 == '=') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_PLUSEQ; return tok; }
        if (c == '-' && c1 == '=') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_MINUSEQ; return tok; }
        if (c == '*' && c1 == '=') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_STAREQ; return tok; }
        if (c == '/' && c1 == '=') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_SLASHEQ; return tok; }
        if (c == '%' && c1 == '=') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_PERCENTEQ; return tok; }
        if (c == '@' && c1 == '=') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_ATEQ; return tok; }
        if (c == '&' && c1 == '=') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_AMPEQ; return tok; }
        if (c == '|' && c1 == '=') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_PIPEEQ; return tok; }
        if (c == '^' && c1 == '=') { ev_lex_adv(L); ev_lex_adv(L); tok.kind = EV_TOK_CARETEQ; return tok; }

        /* Single-character operators and delimiters */
        ev_lex_adv(L);
        switch (c) {
        case '(': L->paren_depth++; tok.kind = EV_TOK_LPAREN; return tok;
        case ')': if (L->paren_depth > 0) L->paren_depth--; tok.kind = EV_TOK_RPAREN; return tok;
        case '[': L->paren_depth++; tok.kind = EV_TOK_LBRACK; return tok;
        case ']': if (L->paren_depth > 0) L->paren_depth--; tok.kind = EV_TOK_RBRACK; return tok;
        case '{': L->paren_depth++; tok.kind = EV_TOK_LBRACE; return tok;
        case '}': if (L->paren_depth > 0) L->paren_depth--; tok.kind = EV_TOK_RBRACE; return tok;
        case ',': tok.kind = EV_TOK_COMMA; return tok;
        case ':': tok.kind = EV_TOK_COLON; return tok;
        case ';': tok.kind = EV_TOK_SEMI; return tok;
        case '.': tok.kind = EV_TOK_DOT; return tok;
        case '=': tok.kind = EV_TOK_ASSIGN; return tok;
        case '+': tok.kind = EV_TOK_PLUS; return tok;
        case '-': tok.kind = EV_TOK_MINUS; return tok;
        case '*': tok.kind = EV_TOK_STAR; return tok;
        case '/': tok.kind = EV_TOK_SLASH; return tok;
        case '%': tok.kind = EV_TOK_PERCENT; return tok;
        case '@': tok.kind = EV_TOK_AT; return tok;
        case '&': tok.kind = EV_TOK_AMP; return tok;
        case '|': tok.kind = EV_TOK_PIPE; return tok;
        case '^': tok.kind = EV_TOK_CARET; return tok;
        case '~': tok.kind = EV_TOK_TILDE; return tok;
        case '<': tok.kind = EV_TOK_LT; return tok;
        case '>': tok.kind = EV_TOK_GT; return tok;
        default:
            ev_syntax_err(L->filename, line, "invalid syntax");
        }
    }
}

static EvTok ev_lex_next_tok(EvLexer *L)
{
    EvTok tok = ev_lex_next_raw(L);
    if (tok.end_line == 0) {
        tok.end_line = L->line;
        tok.end_col = L->col;
    }
    return tok;
}

static void ev_lex_init(EvLexer *L, const char *src, size_t len, const char *filename, int mode)
{
    memset(L, 0, sizeof *L);
    /* Normalize CRLF and CR to LF into a GC-atomic copy */
    char *norm = (char *)rt_alloc_atomic(len + 1);
    size_t out = 0;
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '\r') {
            norm[out++] = '\n';
            if (i + 1 < len && src[i + 1] == '\n') i++;
        } else {
            norm[out++] = src[i];
        }
    }
    norm[out] = '\0';
    L->src = norm;
    L->len = out;
    L->pos = 0;
    L->line = 1;
    L->col = 1;
    L->filename = filename;
    L->mode = mode;
    L->at_bol = 1;
    L->indent_stack[0] = 0;
    L->indent_top = 0;
    L->cur = ev_lex_next_tok(L);
}

static void ev_lex_step(EvLexer *L)
{
    if (L->cur.kind != EV_TOK_NEWLINE && L->cur.kind != EV_TOK_INDENT &&
        L->cur.kind != EV_TOK_DEDENT && L->cur.kind != EV_TOK_EOF) {
        L->last_end_line = L->cur.end_line;
        L->last_end_col = L->cur.end_col;
    }
    if (L->has_peek) {
        L->cur = L->peek_tok;
        L->has_peek = 0;
    } else {
        L->cur = ev_lex_next_tok(L);
    }
}

static EvTok ev_lex_peek(EvLexer *L)
{
    if (!L->has_peek) {
        L->peek_tok = ev_lex_next_tok(L);
        L->has_peek = 1;
    }
    return L->peek_tok;
}

/* =========================================================================
 * Stage 2: Typed AST & Recursive-Descent / Pratt Parser
 * ========================================================================= */

typedef enum {
    EV_N_CONST = 1,
    EV_N_NAME,
    EV_N_LIST,
    EV_N_TUPLE,
    EV_N_SET,
    EV_N_DICT,
    EV_N_UNARY,
    EV_N_BINOP,
    EV_N_BOOLOP,
    EV_N_COMPARE,
    EV_N_IFEXP,
    EV_N_WALRUS,
    EV_N_ATTR,
    EV_N_SUBSCRIPT,
    EV_N_SLICE,
    EV_N_CALL,
    EV_N_STARRED,
    EV_N_LAMBDA,
    EV_N_JOINED_STR,
    EV_N_TEMPLATE_STR,
    EV_N_LISTCOMP,
    EV_N_SETCOMP,
    EV_N_DICTCOMP,
    EV_N_GENEXP,
    EV_N_YIELD,
    EV_N_YIELD_FROM,
    EV_N_AWAIT,
    /* Statements */
    EV_N_SUITE,
    EV_N_EXPR_STMT,
    EV_N_ASSIGN,
    EV_N_AUGASSIGN,
    EV_N_ANNASSIGN,
    EV_N_DEL,
    EV_N_PASS,
    EV_N_BREAK,
    EV_N_CONTINUE,
    EV_N_RETURN,
    EV_N_RAISE,
    EV_N_ASSERT,
    EV_N_IF,
    EV_N_WHILE,
    EV_N_FOR,
    EV_N_ASYNC_FOR,
    EV_N_TRY,
    EV_N_WITH,
    EV_N_ASYNC_WITH,
    EV_N_GLOBAL,
    EV_N_NONLOCAL,
    EV_N_FUNCDEF,
    EV_N_CLASSDEF,
    EV_N_IMPORT,
    EV_N_IMPORT_FROM,
    EV_N_MATCH,
    EV_N_TYPE_ALIAS
} EvNodeKind;

typedef enum {
    EV_OP_ADD = 1,
    EV_OP_SUB,
    EV_OP_MUL,
    EV_OP_DIV,
    EV_OP_FLOORDIV,
    EV_OP_MOD,
    EV_OP_POW,
    EV_OP_LSHIFT,
    EV_OP_RSHIFT,
    EV_OP_BITAND,
    EV_OP_BITOR,
    EV_OP_BITXOR,
    EV_OP_MATMUL,
    /* Unary */
    EV_OP_UPLUS,
    EV_OP_UMINUS,
    EV_OP_INVERT,
    EV_OP_NOT,
    /* Bool */
    EV_OP_AND,
    EV_OP_OR,
    /* Compare */
    EV_OP_EQ,
    EV_OP_NE,
    EV_OP_LT,
    EV_OP_LE,
    EV_OP_GT,
    EV_OP_GE,
    EV_OP_IN,
    EV_OP_NOTIN,
    EV_OP_IS,
    EV_OP_ISNOT
} EvOp;

typedef enum {
    EV_VAR_UNRESOLVED = 0,
    EV_VAR_LOCAL,
    EV_VAR_CELL,
    EV_VAR_FREE,
    EV_VAR_GLOBAL,
    EV_VAR_CLASS_NAME
} EvVarKind;

typedef struct {
    EvNode **items;
    int len;
    int cap;
} EvNodeVec;

static void ev_nvec_push(EvNodeVec *v, EvNode *n)
{
    if (v->len == v->cap) {
        int ncap = v->cap ? v->cap * 2 : 4;
        EvNode **ni = (EvNode **)rt_alloc_kind((size_t)ncap * sizeof(EvNode *), RT_GCK_PTRS);
        if (v->len > 0) memcpy(ni, v->items, (size_t)v->len * sizeof(EvNode *));
        v->items = ni;
        v->cap = ncap;
    }
    v->items[v->len++] = n;
}

typedef struct {
    const char *name;
    EvNode *ann;        /* optional annotation expr */
    EvNode *dflt;       /* default expr or NULL */
    int kind;           /* 0=posonly, 1=pos, 2=varargs, 3=kwonly, 4=varkw */
    int line, col, end_line, end_col;
} EvParam;

typedef struct {
    int kind;           /* 0=TypeVar, 1=TypeVarTuple, 2=ParamSpec */
    const char *name;
    EvNode *bound;
    EvNode *dflt;
    int line, col, end_line, end_col;
} EvTypeParam;

typedef struct {
    EvParam *items;
    int len;
    int nposonly;
    int npos;           /* posonly + regular pos */
    int nkwonly;
    int varargs_idx;    /* -1 if none */
    int varkw_idx;      /* -1 if none */
} EvParams;

typedef struct {
    EvNode *key;        /* NULL for **expr unpacking */
    EvNode *val;
} EvDictEntry;

typedef struct {
    const char *kw;     /* NULL for positional or *star (check is_star) or **kw (check is_dblstar) */
    int is_star;
    int is_dblstar;
    EvNode *val;
    int line, col, end_line, end_col;
} EvCallArg;

typedef struct {
    EvNode *type;       /* NULL for bare except: */
    const char *name;   /* NULL if no `as name` */
    EvNode *name_node;  /* EV_N_NAME resolved by scope pass, or NULL */
    EvNode *body;       /* EV_N_SUITE */
    int line, col, end_line, end_col;
} EvHandler;

typedef struct {
    EvNode *ctx;
    EvNode *target;     /* optional `as target` */
} EvWithItem;

typedef struct {
    const char *name;
    const char *asname;
    EvNode *bind_node;  /* EV_N_NAME for binding */
    int line, col, end_line, end_col;
} EvAlias;

typedef struct {
    int is_expr;                /* 0 = literal string, 1 = formatted expression */
    rt_str lit;                 /* literal bytes when !is_expr */
    const char *debug_prefix;   /* non-NULL when '=' debug specifier present */
    size_t debug_len;
    const char *raw_expr;       /* raw expression text for PEP 750 Interpolation.str */
    size_t raw_expr_len;
    EvNode *expr;               /* expression AST when is_expr */
    int conv;                   /* 0, 's', 'r', 'a' */
    EvNode *spec;               /* optional format spec (EV_N_CONST or EV_N_JOINED_STR) */
} EvFStrPart;

typedef struct {
    EvNode *target;
    EvNode *iter;
    EvNode **ifs;
    int nifs;
    int is_async;
} EvCompClause;

typedef enum {
    EV_PAT_WILD = 1,
    EV_PAT_CAPTURE,
    EV_PAT_SINGLETON,
    EV_PAT_LITERAL,
    EV_PAT_VALUE,
    EV_PAT_OR,
    EV_PAT_AS,
    EV_PAT_SEQ,
    EV_PAT_MAPPING,
    EV_PAT_CLASS
} EvPatternKind;

typedef struct EvPattern EvPattern;
struct EvPattern {
    EvPatternKind kind;
    int line;
    int col;
    int end_line;
    int end_col;
    int is_neg;
    rt_val orig_lit;
    union {
        EvNode *name_node;      /* EV_PAT_CAPTURE */
        rt_val lit;             /* EV_PAT_SINGLETON, EV_PAT_LITERAL */
        EvNode *val_expr;       /* EV_PAT_VALUE (dotted attr chain) */
        struct {
            EvPattern **alts;
            int nalts;
        } orp;
        struct {
            EvPattern *inner;
            EvNode *name_node;
        } asp;
        struct {
            EvPattern **items;
            int nitems;
            int star_idx;       /* -1 if none */
            EvNode *star_name;  /* NULL for *_ */
        } seq;
        struct {
            EvPattern **keys;
            EvPattern **vals;
            int npairs;
            EvNode *rest_name;  /* NULL if no **rest */
        } map;
        struct {
            EvNode *cls_expr;
            EvPattern **pos;
            int npos;
            const char **kw_names;
            EvPattern **kw_pats;
            int nkw;
        } cls;
    } u;
};

typedef struct {
    EvPattern *pat;
    EvNode *guard;
    EvNode *body;
} EvMatchCase;

struct EvNode {
    EvNodeKind kind;
    int line;
    int col;
    int end_line;
    int end_col;
    int paren;
    const char *str_kind;
    union {
        rt_val constant;
        struct {
            const char *id;
            EvVarKind var_kind;
            int slot;
            const rt_name *nm;
        } name;
        struct {
            EvNode **items;
            int len;
            int star_pos;       /* 0 = no EV_N_STARRED item; k > 0 = first star at index k - 1 */
            int *local_slots;   /* optional flat slot array when len >= 4 and all items are EV_VAR_LOCAL */
        } seq;
        struct {
            EvDictEntry *entries;
            int len;
        } dict;
        struct {
            EvOp op;
            EvNode *a;
            EvNode *b;
        } op;
        struct {
            EvNode *left;
            EvOp *ops;
            EvNode **comparators;
            int len;
        } cmp;
        struct {
            EvNode *cond;
            EvNode *body;
            EvNode *orelse;
        } ifexp;
        struct {
            EvNode *target;
            EvNode *val;
        } walrus;
        struct {
            EvNode *obj;
            const char *attr;
            const rt_name *nm;
        } attr;
        struct {
            EvNode *obj;
            EvNode *idx;
        } sub;
        struct {
            EvNode *lower;
            EvNode *upper;
            EvNode *step;
        } slice;
        struct {
            EvNode *callee;
            EvCallArg *args;
            int nargs;
        } call;
        struct {
            EvNode **targets;
            int ntargets;
            EvNode *val;
        } assign;
        struct {
            EvOp op;
            EvNode *target;
            EvNode *val;
        } aug;
        struct {
            EvNode *target;
            EvNode *ann;
            EvNode *val;
            int simple;
        } ann;
        struct {
            EvNode *test;
            EvNode *body;
            EvNode *orelse;
        } ifstmt;
        struct {
            EvNode *target;
            EvNode *iter;
            EvNode *body;
            EvNode *orelse;
        } forstmt;
        struct {
            EvNode *body;
            EvHandler *handlers;
            int nhandlers;
            EvNode *orelse;
            EvNode *finalbody;
            int is_star;
        } trystmt;
        struct {
            EvWithItem *items;
            int nitems;
            EvNode *body;
        } withstmt;
        struct {
            const char **names;
            int len;
        } names;
        struct {
            const char *name;
            EvNode *bind_node;
            EvParams params;
            EvNode *body;       /* EV_N_SUITE for def, expr for lambda */
            EvNode **decos;
            int ndecos;
            EvNode *returns;
            EvTypeParam *type_params;
            int ntype_params;
            EvScope *scope;
            int is_lambda;
            int is_async;
            EvBC *bc;           /* compiled resumable bytecode if generator/coroutine */
        } func;
        struct {
            const char *name;
            EvNode *bind_node;
            EvCallArg *args;    /* bases & keywords */
            int nargs;
            EvNode *body;       /* EV_N_SUITE */
            EvNode **decos;
            int ndecos;
            EvTypeParam *type_params;
            int ntype_params;
            EvScope *scope;
        } cls;
        struct {
            int level;          /* leading dots for from ... import */
            const char *module; /* NULL for bare `from . import x` */
            EvAlias *aliases;
            int naliases;
            int is_star;
            int is_lazy;
        } imp;
        struct {
            EvFStrPart *parts;
            int len;
        } fstr;
        struct {
            EvNode *elt;        /* element (or key for dictcomp) */
            EvNode *val;        /* value for dictcomp, else NULL */
            EvCompClause *clauses;
            int nclauses;
            EvScope *scope;
            int is_async;       /* 1 if any clause is async for */
            EvNode *gen_fn;     /* desugared generator func for genexp (Step 2b VM) */
        } comp;
        struct {
            EvNode *subject;
            EvMatchCase *cases;
            int ncases;
        } matchstmt;
        struct {
            EvNode *name_node;
            EvTypeParam *type_params;
            int ntype_params;
            EvNode *val;
        } typealias;
    } u;
};

static EvNode *ev_node(EvNodeKind kind, int line)
{
    EvNode *n = (EvNode *)rt_alloc_kind(sizeof *n, RT_GCK_IMMUTABLE);
    n->kind = kind;
    n->line = line;
    return n;
}

static EvNode *ev_node_at(EvNodeKind kind, int line, int col)
{
    EvNode *n = ev_node(kind, line);
    n->col = col;
    return n;
}

static void ev_node_span(EvNode *n, const EvNode *start, const EvNode *end)
{
    n->line = start->line;
    n->col = start->col;
    n->end_line = end->end_line;
    n->end_col = end->end_col;
}

static EvNode *ev_name_node(const char *id, int line)
{
    EvNode *n = ev_node(EV_N_NAME, line);
    n->u.name.id = id;
    n->u.name.var_kind = EV_VAR_UNRESOLVED;
    n->u.name.slot = -1;
    return n;
}

typedef struct {
    EvLexer lex;
    const char *filename;
} EvParser;

static void ev_node_end(EvParser *P, EvNode *n)
{
    n->end_line = P->lex.last_end_line;
    n->end_col = P->lex.last_end_col;
}

static EvNode *ev_parse_expr(EvParser *P);
static void ev_expect(EvParser *P, EvTokKind k, const char *msg);
static int ev_match(EvParser *P, EvTokKind k);

static EvTypeParam *ev_parse_type_params(EvParser *P, int *out_n)
{
    *out_n = 0;
    if (!ev_match(P, EV_TOK_LBRACK)) return NULL;
    EvTypeParam *tps = NULL;
    int len = 0, cap = 0;
    while (P->lex.cur.kind != EV_TOK_RBRACK && P->lex.cur.kind != EV_TOK_EOF) {
        EvTok st = P->lex.cur;
        int kind = 0;
        if (ev_match(P, EV_TOK_DSTAR)) kind = 2;
        else if (ev_match(P, EV_TOK_STAR)) kind = 1;
        if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "expected type parameter name");
        const char *nm = P->lex.cur.text;
        ev_lex_step(&P->lex);
        EvNode *bound = NULL;
        if (kind == 0 && ev_match(P, EV_TOK_COLON)) {
            bound = ev_parse_expr(P);
        }
        EvNode *dflt = NULL;
        if (ev_match(P, EV_TOK_ASSIGN)) {
            dflt = ev_parse_expr(P);
        }
        if (len == cap) {
            int ncap = cap ? cap * 2 : 4;
            EvTypeParam *nt = (EvTypeParam *)rt_alloc((size_t)ncap * sizeof(EvTypeParam));
            if (len > 0) memcpy(nt, tps, (size_t)len * sizeof(EvTypeParam));
            tps = nt;
            cap = ncap;
        }
        tps[len].kind = kind;
        tps[len].name = nm;
        tps[len].bound = bound;
        tps[len].dflt = dflt;
        tps[len].line = st.line;
        tps[len].col = st.col;
        tps[len].end_line = P->lex.last_end_line;
        tps[len].end_col = P->lex.last_end_col;
        len++;
        if (!ev_match(P, EV_TOK_COMMA)) break;
    }
    ev_expect(P, EV_TOK_RBRACK, "expected ']'");
    *out_n = len;
    return tps;
}

static EvNode *ev_parse_expr(EvParser *P);
static EvNode *ev_parse_or(EvParser *P);
static EvNode *ev_parse_named_expr(EvParser *P);
static EvNode *ev_parse_star_expr(EvParser *P);
static EvNode *ev_parse_expr_list(EvParser *P, int allow_star, int stop_at_in);
static EvNode *ev_parse_stmt(EvParser *P);
static EvNode *ev_parse_suite(EvParser *P);
static void ev_parse_simple_stmts(EvParser *P, EvNodeVec *out);
static EvNode *ev_parse_primary(EvParser *P);
static EvNode *ev_parse_yield_expr(EvParser *P);
static void ev_check_assign_target(EvParser *P, EvNode *t);

static void ev_expect(EvParser *P, EvTokKind k, const char *msg)
{
    if (P->lex.cur.kind != k) {
        ev_syntax_err(P->filename, P->lex.cur.line, msg ? msg : "invalid syntax");
    }
    ev_lex_step(&P->lex);
}

static int ev_match(EvParser *P, EvTokKind k)
{
    if (P->lex.cur.kind == k) {
        ev_lex_step(&P->lex);
        return 1;
    }
    return 0;
}

static EvParams ev_parse_params(EvParser *P, EvTokKind end_tok, int allow_ann)
{
    EvParams ps;
    memset(&ps, 0, sizeof ps);
    ps.varargs_idx = -1;
    ps.varkw_idx = -1;

    int cap = 0;
    int seen_star = 0;
    int seen_dflt = 0;
    int seen_slash = 0;

    while (P->lex.cur.kind != end_tok && P->lex.cur.kind != EV_TOK_EOF) {
        if (P->lex.cur.kind == EV_TOK_SLASH) {
            if (seen_slash || seen_star || ps.len == 0) {
                ev_syntax_err(P->filename, P->lex.cur.line, "invalid syntax");
            }
            seen_slash = 1;
            for (int i = 0; i < ps.len; i++) ps.items[i].kind = 0;
            ps.nposonly = ps.len;
            ev_lex_step(&P->lex);
            if (!ev_match(P, EV_TOK_COMMA)) break;
            continue;
        }
        if (P->lex.cur.kind == EV_TOK_STAR) {
            if (seen_star) ev_syntax_err(P->filename, P->lex.cur.line, "invalid syntax");
            seen_star = 1;
            ev_lex_step(&P->lex);
            if (P->lex.cur.kind == EV_TOK_IDENT) {
                const char *pname = P->lex.cur.text;
                int pline = P->lex.cur.line, pcol = P->lex.cur.col;
                ev_lex_step(&P->lex);
                EvNode *ann = NULL;
                if (allow_ann && ev_match(P, EV_TOK_COLON)) ann = ev_parse_expr(P);
                if (ps.len == cap) {
                    int ncap = cap ? cap * 2 : 4;
                    EvParam *ni = (EvParam *)rt_alloc((size_t)ncap * sizeof(EvParam));
                    if (ps.len > 0) memcpy(ni, ps.items, (size_t)ps.len * sizeof(EvParam));
                    ps.items = ni;
                    cap = ncap;
                }
                ps.varargs_idx = ps.len;
                ps.items[ps.len].name = pname;
                ps.items[ps.len].ann = ann;
                ps.items[ps.len].dflt = NULL;
                ps.items[ps.len].kind = 2;
                ps.items[ps.len].line = pline;
                ps.items[ps.len].col = pcol;
                ps.items[ps.len].end_line = P->lex.last_end_line;
                ps.items[ps.len].end_col = P->lex.last_end_col;
                ps.len++;
            }
            if (!ev_match(P, EV_TOK_COMMA)) break;
            continue;
        }
        if (P->lex.cur.kind == EV_TOK_DSTAR) {
            ev_lex_step(&P->lex);
            if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "invalid syntax");
            const char *pname = P->lex.cur.text;
            int pline = P->lex.cur.line, pcol = P->lex.cur.col;
            ev_lex_step(&P->lex);
            EvNode *ann = NULL;
            if (allow_ann && ev_match(P, EV_TOK_COLON)) ann = ev_parse_expr(P);
            if (ps.len == cap) {
                int ncap = cap ? cap * 2 : 4;
                EvParam *ni = (EvParam *)rt_alloc((size_t)ncap * sizeof(EvParam));
                if (ps.len > 0) memcpy(ni, ps.items, (size_t)ps.len * sizeof(EvParam));
                ps.items = ni;
                cap = ncap;
            }
            ps.varkw_idx = ps.len;
            ps.items[ps.len].name = pname;
            ps.items[ps.len].ann = ann;
            ps.items[ps.len].dflt = NULL;
            ps.items[ps.len].kind = 4;
            ps.items[ps.len].line = pline;
            ps.items[ps.len].col = pcol;
            ps.items[ps.len].end_line = P->lex.last_end_line;
            ps.items[ps.len].end_col = P->lex.last_end_col;
            ps.len++;
            ev_match(P, EV_TOK_COMMA);
            break;
        }
        if (P->lex.cur.kind != EV_TOK_IDENT) {
            ev_syntax_err(P->filename, P->lex.cur.line, "invalid syntax");
        }
        const char *pname = P->lex.cur.text;
        int pline = P->lex.cur.line;
        int pcol = P->lex.cur.col;
        ev_lex_step(&P->lex);
        EvNode *ann = NULL;
        if (allow_ann && ev_match(P, EV_TOK_COLON)) {
            ann = ev_parse_expr(P);
        }
        int pel = P->lex.last_end_line, pec = P->lex.last_end_col;
        EvNode *dflt = NULL;
        if (ev_match(P, EV_TOK_ASSIGN)) {
            dflt = ev_parse_expr(P);
            if (!seen_star) seen_dflt = 1;
        } else if (!seen_star && seen_dflt) {
            ev_syntax_err(P->filename, pline, "parameter without a default follows parameter with a default");
        }
        if (ps.len == cap) {
            int ncap = cap ? cap * 2 : 4;
            EvParam *ni = (EvParam *)rt_alloc_kind((size_t)ncap * sizeof(EvParam), RT_GCK_IMMUTABLE);
            if (ps.len > 0) memcpy(ni, ps.items, (size_t)ps.len * sizeof(EvParam));
            ps.items = ni;
            cap = ncap;
        }
        ps.items[ps.len].name = pname;
        ps.items[ps.len].ann = ann;
        ps.items[ps.len].dflt = dflt;
        ps.items[ps.len].kind = seen_star ? 3 : 1;
        ps.items[ps.len].line = pline;
        ps.items[ps.len].col = pcol;
        ps.items[ps.len].end_line = pel;
        ps.items[ps.len].end_col = pec;
        ps.len++;
        if (seen_star) ps.nkwonly++;
        else ps.npos++;

        if (!ev_match(P, EV_TOK_COMMA)) break;
    }
    /* Duplicate parameter name check */
    for (int i = 0; i < ps.len; i++) {
        for (int j = i + 1; j < ps.len; j++) {
            if (strcmp(ps.items[i].name, ps.items[j].name) == 0) {
                ev_syntax_err(P->filename, P->lex.cur.line, "duplicate argument in function definition");
            }
        }
    }
    return ps;
}

static void ev_fpart_push(EvFStrPart **arr, int *len, int *cap, EvFStrPart part)
{
    if (*len == *cap) {
        int ncap = *cap ? (*cap * 2) : 4;
        EvFStrPart *na = (EvFStrPart *)rt_alloc_kind((size_t)ncap * sizeof(EvFStrPart), RT_GCK_IMMUTABLE);
        if (*len > 0) memcpy(na, *arr, (size_t)(*len) * sizeof(EvFStrPart));
        *arr = na;
        *cap = ncap;
    }
    (*arr)[(*len)++] = part;
}

static void ev_fpart_push_lit(EvFStrPart **arr, int *len, int *cap, const char *s, size_t slen)
{
    if (slen == 0) return;
    EvFStrPart p;
    memset(&p, 0, sizeof p);
    p.is_expr = 0;
    p.lit.p = ev_strndup(s, slen);
    p.lit.len = (int64_t)slen;
    ev_fpart_push(arr, len, cap, p);
}

static size_t ev_fstr_skip_nested_str(const char *s, size_t len, size_t i)
{
    char q = s[i++];
    int triple = 0;
    if (i + 1 < len && s[i] == q && s[i + 1] == q) { i += 2; triple = 1; }
    while (i < len) {
        char c = s[i];
        if (c == '\\') { i += (i + 1 < len) ? 2 : 1; continue; }
        if (c == q) {
            if (!triple) return i + 1;
            if (i + 2 < len && s[i + 1] == q && s[i + 2] == q) return i + 3;
        }
        i++;
    }
    return i;
}

static size_t ev_fstr_skip_nested_fstr(const char *s, size_t len, size_t i, int in_spec);

static size_t ev_fstr_skip_nested_fstr_expr(const char *s, size_t len, size_t i)
{
    int depth = 0;
    while (i < len) {
        char c = s[i];
        if (c == '#') {
            while (i < len && s[i] != '\n') i++;
            continue;
        }
        if (c == '\'' || c == '"') {
            i = ev_fstr_skip_nested_str(s, len, i);
            continue;
        }
        if (ev_is_ident_start((unsigned char)c)) {
            char c1 = (i + 1 < len) ? s[i + 1] : '\0';
            char c2 = (i + 2 < len) ? s[i + 2] : '\0';
            if ((c == 'f' || c == 'F') && (c1 == '\'' || c1 == '"')) {
                i = ev_fstr_skip_nested_fstr(s, len, i + 1, 0);
                continue;
            }
            if ((c == 'r' || c == 'R' || c == 'b' || c == 'B' || c == 'u' || c == 'U') && (c1 == '\'' || c1 == '"')) {
                i = ev_fstr_skip_nested_str(s, len, i + 1);
                continue;
            }
            if (c2 == '\'' || c2 == '"') {
                char lc0 = (char)tolower((unsigned char)c);
                char lc1 = (char)tolower((unsigned char)c1);
                if ((lc0 == 'r' && lc1 == 'f') || (lc0 == 'f' && lc1 == 'r')) {
                    i = ev_fstr_skip_nested_fstr(s, len, i + 2, 0);
                    continue;
                }
                if ((lc0 == 'r' && lc1 == 'b') || (lc0 == 'b' && lc1 == 'r')) {
                    i = ev_fstr_skip_nested_str(s, len, i + 2);
                    continue;
                }
            }
            while (i < len && ev_is_ident_cont((unsigned char)s[i])) i++;
            continue;
        }
        if (c == '(' || c == '[' || c == '{') { depth++; i++; continue; }
        if (c == ')' || c == ']') { if (depth > 0) depth--; i++; continue; }
        if (c == '}') {
            if (depth == 0) return i;
            depth--;
            i++;
            continue;
        }
        if (c == ':' && depth == 0) {
            i = ev_fstr_skip_nested_fstr(s, len, i + 1, 1);
            return i;
        }
        i++;
    }
    return i;
}

static size_t ev_fstr_skip_nested_fstr(const char *s, size_t len, size_t i, int in_spec)
{
    char q = 0;
    int triple = 0;
    if (!in_spec) {
        q = s[i++];
        if (i + 1 < len && s[i] == q && s[i + 1] == q) { i += 2; triple = 1; }
    }
    while (i < len) {
        char c = s[i];
        if (in_spec && c == '}') return i;
        if (!in_spec && c == q) {
            if (!triple) return i + 1;
            if (i + 2 < len && s[i + 1] == q && s[i + 2] == q) return i + 3;
        }
        if (c == '\\') { i += (i + 1 < len) ? 2 : 1; continue; }
        if (c == '{') {
            if (!in_spec && i + 1 < len && s[i + 1] == '{') { i += 2; continue; }
            i = ev_fstr_skip_nested_fstr_expr(s, len, i + 1);
            if (i < len && s[i] == '}') i++;
            continue;
        }
        if (!in_spec && c == '}' && i + 1 < len && s[i + 1] == '}') { i += 2; continue; }
        i++;
    }
    return i;
}

static EvNode *ev_parse_fstr_expr_text(const char *src, size_t len, const char *filename, int line)
{
    size_t a = 0;
    while (a < len && (src[a] == ' ' || src[a] == '\t' || src[a] == '\n' || src[a] == '\r')) a++;
    size_t b = len;
    while (b > a && (src[b - 1] == ' ' || src[b - 1] == '\t' || src[b - 1] == '\n' || src[b - 1] == '\r')) b--;
    if (a >= b) ev_syntax_err(filename, line, "f-string: valid expression required before '}'");

    EvParser sub;
    memset(&sub, 0, sizeof sub);
    sub.filename = filename;
    ev_lex_init(&sub.lex, src + a, b - a, filename, EV_MODE_EVAL);
    sub.lex.line = line;
    sub.lex.paren_depth = 1;
    EvNode *expr = ev_parse_expr_list(&sub, 1, 0);
    if (sub.lex.cur.kind != EV_TOK_EOF) {
        ev_syntax_err(filename, sub.lex.cur.line, "f-string: invalid syntax");
    }
    return expr;
}

static void ev_parse_fstr_body(EvParser *P, const char *s, size_t len, int line, int is_raw, int in_spec,
                               EvFStrPart **parts, int *plen, int *pcap)
{
    rt_nest_enter();
    EvBuf lit;
    ev_buf_init(&lit);
    size_t i = 0;

    while (i < len) {
        size_t chunk_start = i;
        while (i < len && s[i] != '{' && (in_spec || s[i] != '}')) {
            if (s[i] == '\\' && i + 1 < len) {
                i += 2;
            } else {
                i++;
            }
        }
        if (i > chunk_start) {
            ev_decode_str_escapes(s + chunk_start, i - chunk_start, is_raw, 0, P->filename, line, &lit);
        }
        if (i >= len) break;

        if (!in_spec && s[i] == '}') {
            if (i + 1 < len && s[i + 1] == '}') {
                ev_buf_putc(&lit, '}');
                i += 2;
                continue;
            }
            rt_nest_leave();
            ev_syntax_err(P->filename, line, "f-string: single '}' is not allowed");
        }

        if (s[i] == '{') {
            if (!in_spec && i + 1 < len && s[i + 1] == '{') {
                ev_buf_putc(&lit, '{');
                i += 2;
                continue;
            }
            if (lit.len > 0) {
                ev_fpart_push_lit(parts, plen, pcap, lit.data, lit.len);
                lit.len = 0;
            }
            i++; /* skip '{' */
            size_t expr_start = i;
            int depth = 0;
            size_t eq_pos = (size_t)-1;
            size_t bang_pos = (size_t)-1;
            size_t colon_pos = (size_t)-1;
            size_t end_pos = (size_t)-1;
            char prev_sig = 0;

            while (i < len) {
                char c = s[i];
                if (c == '#') {
                    while (i < len && s[i] != '\n') i++;
                    continue;
                }
                if (c == '\'' || c == '"') {
                    i = ev_fstr_skip_nested_str(s, len, i);
                    prev_sig = '"';
                    continue;
                }
                if (ev_is_ident_start((unsigned char)c)) {
                    char c1 = (i + 1 < len) ? s[i + 1] : '\0';
                    char c2 = (i + 2 < len) ? s[i + 2] : '\0';
                    if ((c == 'f' || c == 'F') && (c1 == '\'' || c1 == '"')) {
                        i = ev_fstr_skip_nested_fstr(s, len, i + 1, 0);
                        prev_sig = '"';
                        continue;
                    }
                    if ((c == 'r' || c == 'R' || c == 'b' || c == 'B' || c == 'u' || c == 'U') && (c1 == '\'' || c1 == '"')) {
                        i = ev_fstr_skip_nested_str(s, len, i + 1);
                        prev_sig = '"';
                        continue;
                    }
                    if (c2 == '\'' || c2 == '"') {
                        char lc0 = (char)tolower((unsigned char)c);
                        char lc1 = (char)tolower((unsigned char)c1);
                        if ((lc0 == 'r' && lc1 == 'f') || (lc0 == 'f' && lc1 == 'r')) {
                            i = ev_fstr_skip_nested_fstr(s, len, i + 2, 0);
                            prev_sig = '"';
                            continue;
                        }
                        if ((lc0 == 'r' && lc1 == 'b') || (lc0 == 'b' && lc1 == 'r')) {
                            i = ev_fstr_skip_nested_str(s, len, i + 2);
                            prev_sig = '"';
                            continue;
                        }
                    }
                    while (i < len && ev_is_ident_cont((unsigned char)s[i])) i++;
                    prev_sig = 'a';
                    continue;
                }
                if (c == '(' || c == '[' || c == '{') {
                    depth++;
                    prev_sig = c;
                    i++;
                    continue;
                }
                if (c == ')' || c == ']') {
                    if (depth > 0) depth--;
                    prev_sig = c;
                    i++;
                    continue;
                }
                if (c == '}') {
                    if (depth == 0) {
                        end_pos = i;
                        i++;
                        break;
                    }
                    depth--;
                    prev_sig = c;
                    i++;
                    continue;
                }
                if (depth == 0) {
                    if (c == ':' && colon_pos == (size_t)-1) {
                        colon_pos = i;
                        i = ev_fstr_skip_nested_fstr(s, len, i + 1, 1);
                        if (i >= len || s[i] != '}') {
                            rt_nest_leave();
                            ev_syntax_err(P->filename, line, "f-string: expecting '}'");
                        }
                        end_pos = i;
                        i++;
                        break;
                    }
                    if (c == '!' && !(i + 1 < len && s[i + 1] == '=')) {
                        bang_pos = i;
                        i++;
                        if (i < len && s[i] != '}' && s[i] != ':') i++;
                        prev_sig = '!';
                        continue;
                    }
                    if (c == '=' && !(i + 1 < len && s[i + 1] == '=') &&
                        prev_sig != '=' && prev_sig != '!' && prev_sig != '<' && prev_sig != '>' && prev_sig != ':') {
                        eq_pos = i;
                        prev_sig = '=';
                        i++;
                        continue;
                    }
                }
                if (c != ' ' && c != '\t' && c != '\n' && c != '\r') prev_sig = c;
                i++;
            }

            if (end_pos == (size_t)-1) {
                rt_nest_leave();
                ev_syntax_err(P->filename, line, "f-string: expecting '}'");
            }

            size_t expr_end = end_pos;
            if (colon_pos != (size_t)-1 && colon_pos < expr_end) expr_end = colon_pos;
            if (bang_pos != (size_t)-1 && bang_pos < expr_end) expr_end = bang_pos;
            if (eq_pos != (size_t)-1 && eq_pos < expr_end) expr_end = eq_pos;

            int conv = 0;
            if (bang_pos != (size_t)-1) {
                size_t after_bang = bang_pos + 1;
                size_t conv_limit = (colon_pos != (size_t)-1) ? colon_pos : end_pos;
                if (after_bang >= conv_limit) {
                    rt_nest_leave();
                    ev_syntax_err(P->filename, line, "f-string: expecting conversion character");
                }
                char cc = s[after_bang];
                if (cc != 's' && cc != 'r' && cc != 'a') {
                    rt_nest_leave();
                    ev_syntax_err(P->filename, line, "f-string: invalid conversion character");
                }
                if (after_bang + 1 != conv_limit) {
                    rt_nest_leave();
                    ev_syntax_err(P->filename, line, "f-string: expecting '}'");
                }
                conv = cc;
            }

            const char *dbg = NULL;
            size_t dbg_len = 0;
            if (eq_pos != (size_t)-1) {
                size_t dbg_end = (bang_pos != (size_t)-1) ? bang_pos : ((colon_pos != (size_t)-1) ? colon_pos : end_pos);
                for (size_t k = eq_pos + 1; k < dbg_end; k++) {
                    char wc = s[k];
                    if (wc != ' ' && wc != '\t' && wc != '\n' && wc != '\r') {
                        rt_nest_leave();
                        ev_syntax_err(P->filename, line, "f-string: invalid syntax");
                    }
                }
                dbg_len = dbg_end - expr_start;
                dbg = ev_strndup(s + expr_start, dbg_len);
                if (conv == 0 && colon_pos == (size_t)-1) {
                    conv = 'r';
                }
            }

            EvNode *expr = ev_parse_fstr_expr_text(s + expr_start, expr_end - expr_start, P->filename, line);
            EvNode *spec_node = NULL;
            if (colon_pos != (size_t)-1) {
                size_t spec_start = colon_pos + 1;
                size_t spec_len = end_pos - spec_start;
                if (spec_len > 0) {
                    EvFStrPart *sparts = NULL;
                    int splen = 0, spcap = 0;
                    ev_parse_fstr_body(P, s + spec_start, spec_len, line, is_raw, 1, &sparts, &splen, &spcap);
                    if (splen == 1 && !sparts[0].is_expr) {
                        spec_node = ev_node(EV_N_CONST, line);
                        spec_node->u.constant = rt_val_str(sparts[0].lit);
                    } else if (splen > 0) {
                        spec_node = ev_node(EV_N_JOINED_STR, line);
                        spec_node->u.fstr.parts = sparts;
                        spec_node->u.fstr.len = splen;
                    }
                }
            }

            EvFStrPart part;
            memset(&part, 0, sizeof part);
            part.is_expr = 1;
            part.debug_prefix = dbg;
            part.debug_len = dbg_len;
            part.raw_expr = ev_strndup(s + expr_start, expr_end - expr_start);
            part.raw_expr_len = expr_end - expr_start;
            part.expr = expr;
            part.conv = conv;
            part.spec = spec_node;
            ev_fpart_push(parts, plen, pcap, part);
        }
    }

    if (lit.len > 0) {
        ev_fpart_push_lit(parts, plen, pcap, lit.data, lit.len);
    }
    rt_nest_leave();
}

static EvNode *ev_parse_for_target(EvParser *P)
{
    int tline = P->lex.cur.line;
    EvNode *first = NULL;
    if (P->lex.cur.kind == EV_TOK_STAR) {
        int sl = P->lex.cur.line;
        ev_lex_step(&P->lex);
        first = ev_node(EV_N_STARRED, sl);
        first->u.op.a = ev_parse_primary(P);
    } else {
        first = ev_parse_primary(P);
    }
    EvNode *target = first;
    if (P->lex.cur.kind == EV_TOK_COMMA) {
        EvNodeVec tv = { NULL, 0, 0 };
        ev_nvec_push(&tv, first);
        while (ev_match(P, EV_TOK_COMMA)) {
            if (P->lex.cur.kind == EV_TOK_IN) break;
            if (P->lex.cur.kind == EV_TOK_STAR) {
                int sl = P->lex.cur.line;
                ev_lex_step(&P->lex);
                EvNode *sn = ev_node(EV_N_STARRED, sl);
                sn->u.op.a = ev_parse_primary(P);
                ev_nvec_push(&tv, sn);
            } else {
                ev_nvec_push(&tv, ev_parse_primary(P));
            }
        }
        target = ev_node(EV_N_TUPLE, tline);
        target->u.seq.items = tv.items;
        target->u.seq.len = tv.len;
    }
    ev_check_assign_target(P, target);
    return target;
}

static EvCompClause *ev_parse_comp_clauses(EvParser *P, int *out_n, int *out_async)
{
    EvCompClause *cs = NULL;
    int len = 0, cap = 0;
    int any_async = 0;
    while (P->lex.cur.kind == EV_TOK_FOR || P->lex.cur.kind == EV_TOK_ASYNC) {
        int is_async = 0;
        if (ev_match(P, EV_TOK_ASYNC)) {
            is_async = 1;
            any_async = 1;
        }
        ev_expect(P, EV_TOK_FOR, "expected 'for' in comprehension");
        EvNode *target = ev_parse_for_target(P);
        ev_expect(P, EV_TOK_IN, "expected 'in' in comprehension");
        EvNode *iter = ev_parse_or(P);
        EvNodeVec ifs = { NULL, 0, 0 };
        while (ev_match(P, EV_TOK_IF)) {
            ev_nvec_push(&ifs, ev_parse_or(P));
        }
        if (len == cap) {
            int ncap = cap ? cap * 2 : 2;
            EvCompClause *nc = (EvCompClause *)rt_alloc((size_t)ncap * sizeof(EvCompClause));
            if (len > 0) memcpy(nc, cs, (size_t)len * sizeof(EvCompClause));
            cs = nc;
            cap = ncap;
        }
        cs[len].target = target;
        cs[len].iter = iter;
        cs[len].ifs = ifs.items;
        cs[len].nifs = ifs.len;
        cs[len].is_async = is_async;
        len++;
    }
    *out_n = len;
    if (out_async) *out_async = any_async;
    return cs;
}

static EvNode *ev_parse_atom(EvParser *P)
{
    EvTok t = P->lex.cur;
    switch (t.kind) {
    case EV_TOK_INT:
    case EV_TOK_FLOAT: {
        EvNode *n = ev_node_at(EV_N_CONST, t.line, t.col);
        n->u.constant = t.lit;
        ev_lex_step(&P->lex);
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_STR:
    case EV_TOK_BYTES:
    case EV_TOK_FSTRING:
    case EV_TOK_TSTRING: {
        int is_b = (t.kind == EV_TOK_BYTES);
        int has_fstr = (t.kind == EV_TOK_FSTRING);
        int has_tstr = (t.kind == EV_TOK_TSTRING);
        int is_u = (t.kind == EV_TOK_STR && (t.str_flags & 4) != 0);
        EvFStrPart *parts = NULL;
        int plen = 0, pcap = 0;
        EvBuf cat;
        ev_buf_init(&cat);

        if (has_fstr || has_tstr) {
            ev_parse_fstr_body(P, t.text, t.len, t.line, (t.str_flags & 1) != 0, 0, &parts, &plen, &pcap);
        } else {
            ev_buf_puts(&cat, t.text, t.len);
        }
        ev_lex_step(&P->lex);
        int multi = 0;

        while (P->lex.cur.kind == EV_TOK_STR || P->lex.cur.kind == EV_TOK_BYTES ||
               P->lex.cur.kind == EV_TOK_FSTRING || P->lex.cur.kind == EV_TOK_TSTRING) {
            EvTok nt = P->lex.cur;
            if ((nt.kind == EV_TOK_BYTES) != is_b) {
                ev_syntax_err(P->filename, nt.line, "cannot mix bytes and nonbytes literals");
            }
            multi = 1;
            if (nt.kind == EV_TOK_TSTRING) {
                if (has_fstr) ev_syntax_err(P->filename, nt.line, "cannot mix t-string and f-string literals");
                if (!has_tstr) {
                    has_tstr = 1;
                    if (cat.len > 0) {
                        ev_fpart_push_lit(&parts, &plen, &pcap, cat.data, cat.len);
                        cat.len = 0;
                    }
                }
                ev_parse_fstr_body(P, nt.text, nt.len, nt.line, (nt.str_flags & 1) != 0, 0, &parts, &plen, &pcap);
            } else if (nt.kind == EV_TOK_FSTRING) {
                if (has_tstr) ev_syntax_err(P->filename, nt.line, "cannot mix t-string and f-string literals");
                if (!has_fstr) {
                    has_fstr = 1;
                    if (cat.len > 0) {
                        ev_fpart_push_lit(&parts, &plen, &pcap, cat.data, cat.len);
                        cat.len = 0;
                    }
                }
                ev_parse_fstr_body(P, nt.text, nt.len, nt.line, (nt.str_flags & 1) != 0, 0, &parts, &plen, &pcap);
            } else if (has_fstr || has_tstr) {
                ev_fpart_push_lit(&parts, &plen, &pcap, nt.text, nt.len);
            } else {
                ev_buf_puts(&cat, nt.text, nt.len);
            }
            ev_lex_step(&P->lex);
        }

        if (has_fstr || has_tstr) {
            EvNode *n = ev_node_at(has_tstr ? EV_N_TEMPLATE_STR : EV_N_JOINED_STR, t.line, t.col);
            n->u.fstr.parts = parts;
            n->u.fstr.len = plen;
            ev_node_end(P, n);
            return n;
        }
        EvNode *n = ev_node_at(EV_N_CONST, t.line, t.col);
        if (!multi) {
            n->u.constant = t.lit;
            if (is_u) n->str_kind = "u";
        } else {
            const char *cp = cat.len > 0 ? ev_strndup(cat.data, cat.len) : "";
            n->u.constant = is_b ? rt_bytes_lit(cp, (int64_t)cat.len)
                                 : rt_val_str((rt_str){ cp, (int64_t)cat.len });
        }
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_TRUE: {
        EvNode *n = ev_node_at(EV_N_CONST, t.line, t.col);
        n->u.constant = rt_val_bool(true);
        ev_lex_step(&P->lex);
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_FALSE: {
        EvNode *n = ev_node_at(EV_N_CONST, t.line, t.col);
        n->u.constant = rt_val_bool(false);
        ev_lex_step(&P->lex);
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_NONE: {
        EvNode *n = ev_node_at(EV_N_CONST, t.line, t.col);
        n->u.constant = rt_val_none();
        ev_lex_step(&P->lex);
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_ELLIPSIS: {
        EvNode *n = ev_node_at(EV_N_CONST, t.line, t.col);
        n->u.constant = rt_ellipsis();
        ev_lex_step(&P->lex);
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_IDENT: {
        ev_lex_step(&P->lex);
        EvNode *n = ev_name_node(t.text, t.line);
        n->col = t.col;
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_LPAREN: {
        ev_lex_step(&P->lex);
        if (ev_match(P, EV_TOK_RPAREN)) {
            EvNode *n = ev_node_at(EV_N_TUPLE, t.line, t.col);
            ev_node_end(P, n);
            return n;
        }
        if (P->lex.cur.kind == EV_TOK_YIELD) {
            EvNode *yn = ev_parse_yield_expr(P);
            ev_expect(P, EV_TOK_RPAREN, "expected ')'");
            yn->paren = 1;
            return yn;
        }
        EvNode *first = ev_parse_star_expr(P);
        if (P->lex.cur.kind == EV_TOK_FOR || P->lex.cur.kind == EV_TOK_ASYNC) {
            if (first->kind == EV_N_STARRED) {
                ev_syntax_err(P->filename, first->line, "iterable unpacking cannot be used in comprehension");
            }
            int nc = 0, has_async = 0;
            EvCompClause *cs = ev_parse_comp_clauses(P, &nc, &has_async);
            ev_expect(P, EV_TOK_RPAREN, "expected ')'");
            EvNode *n = ev_node_at(EV_N_GENEXP, t.line, t.col);
            n->u.comp.elt = first;
            n->u.comp.clauses = cs;
            n->u.comp.nclauses = nc;
            n->u.comp.is_async = has_async;
            ev_node_end(P, n);
            return n;
        }
        if (P->lex.cur.kind == EV_TOK_COMMA) {
            EvNodeVec v = { NULL, 0, 0 };
            ev_nvec_push(&v, first);
            while (ev_match(P, EV_TOK_COMMA)) {
                if (P->lex.cur.kind == EV_TOK_RPAREN) break;
                ev_nvec_push(&v, ev_parse_star_expr(P));
            }
            ev_expect(P, EV_TOK_RPAREN, "expected ')'");
            EvNode *n = ev_node_at(EV_N_TUPLE, t.line, t.col);
            n->u.seq.items = v.items;
            n->u.seq.len = v.len;
            ev_node_end(P, n);
            return n;
        }
        ev_expect(P, EV_TOK_RPAREN, "expected ')'");
        first->paren = 1;
        return first;
    }
    case EV_TOK_LBRACK: {
        ev_lex_step(&P->lex);
        EvNodeVec v = { NULL, 0, 0 };
        if (P->lex.cur.kind != EV_TOK_RBRACK) {
            EvNode *first = ev_parse_star_expr(P);
            if (P->lex.cur.kind == EV_TOK_FOR || P->lex.cur.kind == EV_TOK_ASYNC) {
                if (first->kind == EV_N_STARRED) {
                    ev_syntax_err(P->filename, first->line, "iterable unpacking cannot be used in comprehension");
                }
                int nc = 0, has_async = 0;
                EvCompClause *cs = ev_parse_comp_clauses(P, &nc, &has_async);
                ev_expect(P, EV_TOK_RBRACK, "expected ']'");
                EvNode *n = ev_node_at(EV_N_LISTCOMP, t.line, t.col);
                n->u.comp.elt = first;
                n->u.comp.clauses = cs;
                n->u.comp.nclauses = nc;
                n->u.comp.is_async = has_async;
                ev_node_end(P, n);
                return n;
            }
            ev_nvec_push(&v, first);
            while (ev_match(P, EV_TOK_COMMA)) {
                if (P->lex.cur.kind == EV_TOK_RBRACK) break;
                ev_nvec_push(&v, ev_parse_star_expr(P));
            }
        }
        ev_expect(P, EV_TOK_RBRACK, "expected ']'");
        EvNode *n = ev_node_at(EV_N_LIST, t.line, t.col);
        n->u.seq.items = v.items;
        n->u.seq.len = v.len;
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_LBRACE: {
        ev_lex_step(&P->lex);
        if (ev_match(P, EV_TOK_RBRACE)) {
            EvNode *n = ev_node_at(EV_N_DICT, t.line, t.col);
            ev_node_end(P, n);
            return n;
        }
        int is_dict = 0;
        EvDictEntry *dents = NULL;
        int dlen = 0, dcap = 0;
        EvNodeVec sitems = { NULL, 0, 0 };

        if (P->lex.cur.kind == EV_TOK_DSTAR) {
            is_dict = 1;
            ev_lex_step(&P->lex);
            EvNode *v = ev_parse_expr(P);
            dcap = 4;
            dents = (EvDictEntry *)rt_alloc((size_t)dcap * sizeof(EvDictEntry));
            dents[dlen].key = NULL;
            dents[dlen].val = v;
            dlen++;
        } else {
            EvNode *first = ev_parse_star_expr(P);
            if (ev_match(P, EV_TOK_COLON)) {
                is_dict = 1;
                EvNode *val = ev_parse_expr(P);
                if (P->lex.cur.kind == EV_TOK_FOR || P->lex.cur.kind == EV_TOK_ASYNC) {
                    if (first->kind == EV_N_STARRED) {
                        ev_syntax_err(P->filename, first->line, "dict unpacking cannot be used in dict comprehension");
                    }
                    int nc = 0, has_async = 0;
                    EvCompClause *cs = ev_parse_comp_clauses(P, &nc, &has_async);
                    ev_expect(P, EV_TOK_RBRACE, "expected '}'");
                    EvNode *n = ev_node_at(EV_N_DICTCOMP, t.line, t.col);
                    n->u.comp.elt = first;
                    n->u.comp.val = val;
                    n->u.comp.clauses = cs;
                    n->u.comp.nclauses = nc;
                    n->u.comp.is_async = has_async;
                    ev_node_end(P, n);
                    return n;
                }
                dcap = 4;
                dents = (EvDictEntry *)rt_alloc((size_t)dcap * sizeof(EvDictEntry));
                dents[dlen].key = first;
                dents[dlen].val = val;
                dlen++;
            } else {
                if (P->lex.cur.kind == EV_TOK_FOR || P->lex.cur.kind == EV_TOK_ASYNC) {
                    if (first->kind == EV_N_STARRED) {
                        ev_syntax_err(P->filename, first->line, "iterable unpacking cannot be used in comprehension");
                    }
                    int nc = 0, has_async = 0;
                    EvCompClause *cs = ev_parse_comp_clauses(P, &nc, &has_async);
                    ev_expect(P, EV_TOK_RBRACE, "expected '}'");
                    EvNode *n = ev_node_at(EV_N_SETCOMP, t.line, t.col);
                    n->u.comp.elt = first;
                    n->u.comp.clauses = cs;
                    n->u.comp.nclauses = nc;
                    n->u.comp.is_async = has_async;
                    ev_node_end(P, n);
                    return n;
                }
                ev_nvec_push(&sitems, first);
            }
        }

        if (is_dict) {
            while (ev_match(P, EV_TOK_COMMA)) {
                if (P->lex.cur.kind == EV_TOK_RBRACE) break;
                if (dlen == dcap) {
                    int ncap = dcap ? dcap * 2 : 4;
                    EvDictEntry *nd = (EvDictEntry *)rt_alloc((size_t)ncap * sizeof(EvDictEntry));
                    if (dlen > 0) memcpy(nd, dents, (size_t)dlen * sizeof(EvDictEntry));
                    dents = nd;
                    dcap = ncap;
                }
                if (ev_match(P, EV_TOK_DSTAR)) {
                    dents[dlen].key = NULL;
                    dents[dlen].val = ev_parse_expr(P);
                    dlen++;
                } else {
                    EvNode *k = ev_parse_expr(P);
                    ev_expect(P, EV_TOK_COLON, "expected ':' in dict display");
                    EvNode *v = ev_parse_expr(P);
                    dents[dlen].key = k;
                    dents[dlen].val = v;
                    dlen++;
                }
            }
            ev_expect(P, EV_TOK_RBRACE, "expected '}'");
            EvNode *n = ev_node_at(EV_N_DICT, t.line, t.col);
            n->u.dict.entries = dents;
            n->u.dict.len = dlen;
            ev_node_end(P, n);
            return n;
        } else {
            while (ev_match(P, EV_TOK_COMMA)) {
                if (P->lex.cur.kind == EV_TOK_RBRACE) break;
                ev_nvec_push(&sitems, ev_parse_star_expr(P));
            }
            ev_expect(P, EV_TOK_RBRACE, "expected '}'");
            EvNode *n = ev_node_at(EV_N_SET, t.line, t.col);
            n->u.seq.items = sitems.items;
            n->u.seq.len = sitems.len;
            ev_node_end(P, n);
            return n;
        }
    }
    case EV_TOK_YIELD:
        return ev_parse_yield_expr(P);
    case EV_TOK_AWAIT:
        ev_syntax_err(P->filename, t.line, "invalid syntax");
    default:
        ev_syntax_err(P->filename, t.line, "invalid syntax");
    }
}

static EvCallArg *ev_parse_call_args(EvParser *P, int *out_n)
{
    EvCallArg *args = NULL;
    int len = 0, cap = 0;
    while (P->lex.cur.kind != EV_TOK_RPAREN && P->lex.cur.kind != EV_TOK_EOF) {
        if (len == cap) {
            int ncap = cap ? cap * 2 : 4;
            EvCallArg *na = (EvCallArg *)rt_alloc_kind((size_t)ncap * sizeof(EvCallArg), RT_GCK_IMMUTABLE);
            if (len > 0) memcpy(na, args, (size_t)len * sizeof(EvCallArg));
            args = na;
            cap = ncap;
        }
        EvCallArg *a = &args[len];
        memset(a, 0, sizeof *a);
        a->line = P->lex.cur.line;
        a->col = P->lex.cur.col;
        if (ev_match(P, EV_TOK_DSTAR)) {
            a->is_dblstar = 1;
            a->val = ev_parse_expr(P);
        } else if (ev_match(P, EV_TOK_STAR)) {
            a->is_star = 1;
            a->val = ev_parse_expr(P);
        } else if (P->lex.cur.kind == EV_TOK_IDENT && ev_lex_peek(&P->lex).kind == EV_TOK_ASSIGN) {
            a->kw = P->lex.cur.text;
            ev_lex_step(&P->lex);
            ev_lex_step(&P->lex);
            a->val = ev_parse_expr(P);
        } else {
            if (P->lex.cur.kind == EV_TOK_YIELD) {
                a->val = ev_parse_yield_expr(P);
                len++;
                if (!ev_match(P, EV_TOK_COMMA)) break;
                continue;
            }
            a->val = ev_parse_named_expr(P);
            if (P->lex.cur.kind == EV_TOK_FOR || P->lex.cur.kind == EV_TOK_ASYNC) {
                if (len > 0) {
                    ev_syntax_err(P->filename, P->lex.cur.line, "Generator expression must be parenthesized");
                }
                int nc = 0, has_async = 0;
                EvCompClause *cs = ev_parse_comp_clauses(P, &nc, &has_async);
                if (P->lex.cur.kind != EV_TOK_RPAREN) {
                    ev_syntax_err(P->filename, P->lex.cur.line, "Generator expression must be parenthesized");
                }
                EvNode *gn = ev_node(EV_N_GENEXP, a->val->line);
                gn->col = a->val->col;
                gn->u.comp.elt = a->val;
                gn->u.comp.clauses = cs;
                gn->u.comp.nclauses = nc;
                gn->u.comp.is_async = has_async;
                ev_node_end(P, gn);
                a->val = gn;
            }
        }
        a->end_line = P->lex.last_end_line;
        a->end_col = P->lex.last_end_col;
        len++;
        if (!ev_match(P, EV_TOK_COMMA)) break;
    }
    *out_n = len;
    return args;
}

static EvNode *ev_parse_slice_item(EvParser *P)
{
    int line = P->lex.cur.line;
    int col = P->lex.cur.col;
    EvNode *lower = NULL;
    if (P->lex.cur.kind != EV_TOK_COLON) {
        lower = ev_parse_named_expr(P);
    }
    if (!ev_match(P, EV_TOK_COLON)) {
        return lower;
    }
    EvNode *upper = NULL;
    EvNode *step = NULL;
    if (P->lex.cur.kind != EV_TOK_COLON && P->lex.cur.kind != EV_TOK_COMMA && P->lex.cur.kind != EV_TOK_RBRACK) {
        upper = ev_parse_expr(P);
    }
    if (ev_match(P, EV_TOK_COLON)) {
        if (P->lex.cur.kind != EV_TOK_COMMA && P->lex.cur.kind != EV_TOK_RBRACK) {
            step = ev_parse_expr(P);
        }
    }
    EvNode *sl = ev_node_at(EV_N_SLICE, line, col);
    sl->u.slice.lower = lower;
    sl->u.slice.upper = upper;
    sl->u.slice.step = step;
    ev_node_end(P, sl);
    return sl;
}

static EvNode *ev_parse_primary(EvParser *P)
{
    rt_nest_enter();
    int sline = P->lex.cur.line;
    int scol = P->lex.cur.col;
    EvNode *n = ev_parse_atom(P);
    for (;;) {
        if (ev_match(P, EV_TOK_DOT)) {
            if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "expected attribute name");
            EvNode *a = ev_node_at(EV_N_ATTR, sline, scol);
            a->u.attr.obj = n;
            a->u.attr.attr = P->lex.cur.text;
            ev_lex_step(&P->lex);
            ev_node_end(P, a);
            n = a;
        } else if (ev_match(P, EV_TOK_LPAREN)) {
            int nargs = 0;
            EvCallArg *args = ev_parse_call_args(P, &nargs);
            ev_expect(P, EV_TOK_RPAREN, "expected ')'");
            EvNode *c = ev_node_at(EV_N_CALL, sline, scol);
            c->u.call.callee = n;
            c->u.call.args = args;
            c->u.call.nargs = nargs;
            ev_node_end(P, c);
            n = c;
        } else if (ev_match(P, EV_TOK_LBRACK)) {
            EvNode *first = ev_parse_slice_item(P);
            EvNode *idx = first;
            if (P->lex.cur.kind == EV_TOK_COMMA) {
                EvNodeVec v = { NULL, 0, 0 };
                ev_nvec_push(&v, first);
                while (ev_match(P, EV_TOK_COMMA)) {
                    if (P->lex.cur.kind == EV_TOK_RBRACK) break;
                    ev_nvec_push(&v, ev_parse_slice_item(P));
                }
                EvNode *tup = ev_node_at(EV_N_TUPLE, first->line, first->col);
                tup->u.seq.items = v.items;
                tup->u.seq.len = v.len;
                ev_node_end(P, tup);
                idx = tup;
            }
            ev_expect(P, EV_TOK_RBRACK, "expected ']'");
            EvNode *s = ev_node_at(EV_N_SUBSCRIPT, sline, scol);
            s->u.sub.obj = n;
            s->u.sub.idx = idx;
            ev_node_end(P, s);
            n = s;
        } else {
            break;
        }
    }
    rt_nest_leave();
    return n;
}

static EvNode *ev_parse_factor(EvParser *P);

static EvNode *ev_parse_yield_expr(EvParser *P)
{
    int line = P->lex.cur.line;
    int col = P->lex.cur.col;
    ev_expect(P, EV_TOK_YIELD, "expected 'yield'");
    if (ev_match(P, EV_TOK_FROM)) {
        EvNode *n = ev_node_at(EV_N_YIELD_FROM, line, col);
        n->u.op.a = ev_parse_expr(P);
        ev_node_end(P, n);
        return n;
    }
    EvNode *n = ev_node_at(EV_N_YIELD, line, col);
    EvTokKind k = P->lex.cur.kind;
    if (k != EV_TOK_NEWLINE && k != EV_TOK_SEMI && k != EV_TOK_EOF &&
        k != EV_TOK_RPAREN && k != EV_TOK_RBRACK && k != EV_TOK_RBRACE && k != EV_TOK_ASSIGN) {
        n->u.op.a = ev_parse_expr_list(P, 1, 0);
    }
    ev_node_end(P, n);
    return n;
}

static EvNode *ev_parse_await_primary(EvParser *P)
{
    if (P->lex.cur.kind == EV_TOK_AWAIT) {
        int line = P->lex.cur.line;
        int col = P->lex.cur.col;
        ev_lex_step(&P->lex);
        EvNode *n = ev_node_at(EV_N_AWAIT, line, col);
        n->u.op.a = ev_parse_primary(P);
        ev_node_end(P, n);
        return n;
    }
    return ev_parse_primary(P);
}

static EvNode *ev_parse_power(EvParser *P)
{
    int sline = P->lex.cur.line;
    int scol = P->lex.cur.col;
    EvNode *left = ev_parse_await_primary(P);
    if (P->lex.cur.kind == EV_TOK_DSTAR) {
        ev_lex_step(&P->lex);
        EvNode *right = ev_parse_factor(P);
        EvNode *n = ev_node_at(EV_N_BINOP, sline, scol);
        n->u.op.op = EV_OP_POW;
        n->u.op.a = left;
        n->u.op.b = right;
        ev_node_end(P, n);
        return n;
    }
    return left;
}

static EvNode *ev_parse_factor(EvParser *P)
{
    EvTokKind k = P->lex.cur.kind;
    if (k == EV_TOK_PLUS || k == EV_TOK_MINUS || k == EV_TOK_TILDE) {
        int line = P->lex.cur.line;
        int col = P->lex.cur.col;
        ev_lex_step(&P->lex);
        EvNode *n = ev_node_at(EV_N_UNARY, line, col);
        n->u.op.op = (k == EV_TOK_PLUS) ? EV_OP_UPLUS : (k == EV_TOK_MINUS) ? EV_OP_UMINUS : EV_OP_INVERT;
        n->u.op.a = ev_parse_factor(P);
        ev_node_end(P, n);
        return n;
    }
    return ev_parse_power(P);
}

static EvNode *ev_parse_term(EvParser *P)
{
    int sline = P->lex.cur.line;
    int scol = P->lex.cur.col;
    EvNode *left = ev_parse_factor(P);
    for (;;) {
        EvTokKind k = P->lex.cur.kind;
        EvOp op;
        if (k == EV_TOK_STAR) op = EV_OP_MUL;
        else if (k == EV_TOK_AT) op = EV_OP_MATMUL;
        else if (k == EV_TOK_SLASH) op = EV_OP_DIV;
        else if (k == EV_TOK_DSLASH) op = EV_OP_FLOORDIV;
        else if (k == EV_TOK_PERCENT) op = EV_OP_MOD;
        else break;
        ev_lex_step(&P->lex);
        EvNode *right = ev_parse_factor(P);
        EvNode *n = ev_node_at(EV_N_BINOP, sline, scol);
        n->u.op.op = op;
        n->u.op.a = left;
        n->u.op.b = right;
        ev_node_end(P, n);
        left = n;
    }
    return left;
}

static EvNode *ev_parse_arith(EvParser *P)
{
    int sline = P->lex.cur.line;
    int scol = P->lex.cur.col;
    EvNode *left = ev_parse_term(P);
    while (P->lex.cur.kind == EV_TOK_PLUS || P->lex.cur.kind == EV_TOK_MINUS) {
        EvOp op = (P->lex.cur.kind == EV_TOK_PLUS) ? EV_OP_ADD : EV_OP_SUB;
        ev_lex_step(&P->lex);
        EvNode *right = ev_parse_term(P);
        EvNode *n = ev_node_at(EV_N_BINOP, sline, scol);
        n->u.op.op = op;
        n->u.op.a = left;
        n->u.op.b = right;
        ev_node_end(P, n);
        left = n;
    }
    return left;
}

static EvNode *ev_parse_shift(EvParser *P)
{
    int sline = P->lex.cur.line;
    int scol = P->lex.cur.col;
    EvNode *left = ev_parse_arith(P);
    while (P->lex.cur.kind == EV_TOK_LSHIFT || P->lex.cur.kind == EV_TOK_RSHIFT) {
        EvOp op = (P->lex.cur.kind == EV_TOK_LSHIFT) ? EV_OP_LSHIFT : EV_OP_RSHIFT;
        ev_lex_step(&P->lex);
        EvNode *right = ev_parse_arith(P);
        EvNode *n = ev_node_at(EV_N_BINOP, sline, scol);
        n->u.op.op = op;
        n->u.op.a = left;
        n->u.op.b = right;
        ev_node_end(P, n);
        left = n;
    }
    return left;
}

static EvNode *ev_parse_bitand(EvParser *P)
{
    int sline = P->lex.cur.line;
    int scol = P->lex.cur.col;
    EvNode *left = ev_parse_shift(P);
    while (P->lex.cur.kind == EV_TOK_AMP) {
        ev_lex_step(&P->lex);
        EvNode *right = ev_parse_shift(P);
        EvNode *n = ev_node_at(EV_N_BINOP, sline, scol);
        n->u.op.op = EV_OP_BITAND;
        n->u.op.a = left;
        n->u.op.b = right;
        ev_node_end(P, n);
        left = n;
    }
    return left;
}

static EvNode *ev_parse_bitxor(EvParser *P)
{
    int sline = P->lex.cur.line;
    int scol = P->lex.cur.col;
    EvNode *left = ev_parse_bitand(P);
    while (P->lex.cur.kind == EV_TOK_CARET) {
        ev_lex_step(&P->lex);
        EvNode *right = ev_parse_bitand(P);
        EvNode *n = ev_node_at(EV_N_BINOP, sline, scol);
        n->u.op.op = EV_OP_BITXOR;
        n->u.op.a = left;
        n->u.op.b = right;
        ev_node_end(P, n);
        left = n;
    }
    return left;
}

static EvNode *ev_parse_bitor(EvParser *P)
{
    int sline = P->lex.cur.line;
    int scol = P->lex.cur.col;
    EvNode *left = ev_parse_bitxor(P);
    while (P->lex.cur.kind == EV_TOK_PIPE) {
        ev_lex_step(&P->lex);
        EvNode *right = ev_parse_bitxor(P);
        EvNode *n = ev_node_at(EV_N_BINOP, sline, scol);
        n->u.op.op = EV_OP_BITOR;
        n->u.op.a = left;
        n->u.op.b = right;
        ev_node_end(P, n);
        left = n;
    }
    return left;
}

static EvNode *ev_parse_comparison(EvParser *P)
{
    int sline = P->lex.cur.line;
    int scol = P->lex.cur.col;
    EvNode *left = ev_parse_bitor(P);
    EvOp *ops = NULL;
    EvNode **comps = NULL;
    int len = 0, cap = 0;

    for (;;) {
        EvTokKind k = P->lex.cur.kind;
        EvOp op;
        if (k == EV_TOK_EQ) { op = EV_OP_EQ; ev_lex_step(&P->lex); }
        else if (k == EV_TOK_NE) { op = EV_OP_NE; ev_lex_step(&P->lex); }
        else if (k == EV_TOK_LT) { op = EV_OP_LT; ev_lex_step(&P->lex); }
        else if (k == EV_TOK_LE) { op = EV_OP_LE; ev_lex_step(&P->lex); }
        else if (k == EV_TOK_GT) { op = EV_OP_GT; ev_lex_step(&P->lex); }
        else if (k == EV_TOK_GE) { op = EV_OP_GE; ev_lex_step(&P->lex); }
        else if (k == EV_TOK_IN) { op = EV_OP_IN; ev_lex_step(&P->lex); }
        else if (k == EV_TOK_NOT && ev_lex_peek(&P->lex).kind == EV_TOK_IN) {
            op = EV_OP_NOTIN;
            ev_lex_step(&P->lex);
            ev_lex_step(&P->lex);
        } else if (k == EV_TOK_IS) {
            ev_lex_step(&P->lex);
            if (ev_match(P, EV_TOK_NOT)) op = EV_OP_ISNOT;
            else op = EV_OP_IS;
        } else {
            break;
        }
        EvNode *rhs = ev_parse_bitor(P);
        if (len == cap) {
            int ncap = cap ? cap * 2 : 4;
            EvOp *no = (EvOp *)rt_alloc_atomic((size_t)ncap * sizeof(EvOp));
            EvNode **nc = (EvNode **)rt_alloc_kind((size_t)ncap * sizeof(EvNode *), RT_GCK_PTRS);
            if (len > 0) {
                memcpy(no, ops, (size_t)len * sizeof(EvOp));
                memcpy(nc, comps, (size_t)len * sizeof(EvNode *));
            }
            ops = no;
            comps = nc;
            cap = ncap;
        }
        ops[len] = op;
        comps[len] = rhs;
        len++;
    }
    if (len == 0) return left;
    EvNode *n = ev_node_at(EV_N_COMPARE, sline, scol);
    n->u.cmp.left = left;
    n->u.cmp.ops = ops;
    n->u.cmp.comparators = comps;
    n->u.cmp.len = len;
    ev_node_end(P, n);
    return n;
}

static EvNode *ev_parse_not(EvParser *P)
{
    if (P->lex.cur.kind == EV_TOK_NOT) {
        int line = P->lex.cur.line;
        int col = P->lex.cur.col;
        ev_lex_step(&P->lex);
        EvNode *n = ev_node_at(EV_N_UNARY, line, col);
        n->u.op.op = EV_OP_NOT;
        n->u.op.a = ev_parse_not(P);
        ev_node_end(P, n);
        return n;
    }
    return ev_parse_comparison(P);
}

static EvNode *ev_parse_and(EvParser *P)
{
    int sline = P->lex.cur.line;
    int scol = P->lex.cur.col;
    EvNode *left = ev_parse_not(P);
    while (P->lex.cur.kind == EV_TOK_AND) {
        ev_lex_step(&P->lex);
        EvNode *right = ev_parse_not(P);
        EvNode *n = ev_node_at(EV_N_BOOLOP, sline, scol);
        n->u.op.op = EV_OP_AND;
        n->u.op.a = left;
        n->u.op.b = right;
        ev_node_end(P, n);
        left = n;
    }
    return left;
}

static EvNode *ev_parse_or(EvParser *P)
{
    int sline = P->lex.cur.line;
    int scol = P->lex.cur.col;
    EvNode *left = ev_parse_and(P);
    while (P->lex.cur.kind == EV_TOK_OR) {
        ev_lex_step(&P->lex);
        EvNode *right = ev_parse_and(P);
        EvNode *n = ev_node_at(EV_N_BOOLOP, sline, scol);
        n->u.op.op = EV_OP_OR;
        n->u.op.a = left;
        n->u.op.b = right;
        ev_node_end(P, n);
        left = n;
    }
    return left;
}

static EvNode *ev_parse_expr(EvParser *P)
{
    int sline = P->lex.cur.line;
    int scol = P->lex.cur.col;
    if (P->lex.cur.kind == EV_TOK_LAMBDA) {
        ev_lex_step(&P->lex);
        EvParams ps = ev_parse_params(P, EV_TOK_COLON, 0);
        ev_expect(P, EV_TOK_COLON, "expected ':' in lambda");
        EvNode *body = ev_parse_expr(P);
        EvNode *n = ev_node_at(EV_N_LAMBDA, sline, scol);
        n->u.func.name = "<lambda>";
        n->u.func.params = ps;
        n->u.func.body = body;
        n->u.func.is_lambda = 1;
        ev_node_end(P, n);
        return n;
    }
    EvNode *body = ev_parse_or(P);
    if (P->lex.cur.kind == EV_TOK_IF) {
        ev_lex_step(&P->lex);
        EvNode *cond = ev_parse_or(P);
        ev_expect(P, EV_TOK_ELSE, "expected 'else' after 'if' expression");
        EvNode *orelse = ev_parse_expr(P);
        EvNode *n = ev_node_at(EV_N_IFEXP, sline, scol);
        n->u.ifexp.cond = cond;
        n->u.ifexp.body = body;
        n->u.ifexp.orelse = orelse;
        ev_node_end(P, n);
        return n;
    }
    return body;
}

static EvNode *ev_parse_named_expr(EvParser *P)
{
    EvNode *e = ev_parse_expr(P);
    if (P->lex.cur.kind == EV_TOK_WALRUS) {
        int line = P->lex.cur.line;
        if (e->kind != EV_N_NAME) {
            ev_syntax_err(P->filename, line, "cannot use assignment expressions with this target");
        }
        ev_lex_step(&P->lex);
        EvNode *val = ev_parse_expr(P);
        EvNode *n = ev_node(EV_N_WALRUS, e->line);
        n->u.walrus.target = e;
        n->u.walrus.val = val;
        ev_node_span(n, e, val);
        return n;
    }
    return e;
}

static EvNode *ev_parse_star_expr(EvParser *P)
{
    if (P->lex.cur.kind == EV_TOK_STAR) {
        int line = P->lex.cur.line;
        int col = P->lex.cur.col;
        ev_lex_step(&P->lex);
        EvNode *n = ev_node_at(EV_N_STARRED, line, col);
        n->u.op.a = ev_parse_bitor(P);
        ev_node_end(P, n);
        return n;
    }
    return ev_parse_named_expr(P);
}

static EvNode *ev_parse_expr_list(EvParser *P, int allow_star, int stop_at_in)
{
    EvNode *first = allow_star ? ev_parse_star_expr(P) : ev_parse_named_expr(P);
    if (P->lex.cur.kind != EV_TOK_COMMA) return first;
    EvNodeVec v = { NULL, 0, 0 };
    ev_nvec_push(&v, first);
    while (ev_match(P, EV_TOK_COMMA)) {
        EvTokKind k = P->lex.cur.kind;
        if (k == EV_TOK_NEWLINE || k == EV_TOK_SEMI || k == EV_TOK_EOF ||
            k == EV_TOK_ASSIGN || k == EV_TOK_COLON || k == EV_TOK_RPAREN ||
            k == EV_TOK_RBRACK || (stop_at_in && k == EV_TOK_IN)) {
            break;
        }
        ev_nvec_push(&v, allow_star ? ev_parse_star_expr(P) : ev_parse_named_expr(P));
    }
    EvNode *t = ev_node_at(EV_N_TUPLE, first->line, first->col);
    t->u.seq.items = v.items;
    t->u.seq.len = v.len;
    ev_node_end(P, t);
    return t;
}

static EvOp ev_aug_op_of(EvTokKind k)
{
    switch (k) {
    case EV_TOK_PLUSEQ:    return EV_OP_ADD;
    case EV_TOK_MINUSEQ:   return EV_OP_SUB;
    case EV_TOK_STAREQ:    return EV_OP_MUL;
    case EV_TOK_DSTAREQ:   return EV_OP_POW;
    case EV_TOK_SLASHEQ:   return EV_OP_DIV;
    case EV_TOK_DSLASHEQ:  return EV_OP_FLOORDIV;
    case EV_TOK_PERCENTEQ: return EV_OP_MOD;
    case EV_TOK_ATEQ:      return EV_OP_MATMUL;
    case EV_TOK_AMPEQ:     return EV_OP_BITAND;
    case EV_TOK_PIPEEQ:    return EV_OP_BITOR;
    case EV_TOK_CARETEQ:   return EV_OP_BITXOR;
    case EV_TOK_LSHIFTEQ:  return EV_OP_LSHIFT;
    case EV_TOK_RSHIFTEQ:  return EV_OP_RSHIFT;
    default:               return (EvOp)0;
    }
}

static void ev_check_assign_target(EvParser *P, EvNode *t)
{
    switch (t->kind) {
    case EV_N_NAME:
    case EV_N_ATTR:
    case EV_N_SUBSCRIPT:
        return;
    case EV_N_TUPLE:
    case EV_N_LIST: {
        int stars = 0;
        for (int i = 0; i < t->u.seq.len; i++) {
            EvNode *it = t->u.seq.items[i];
            if (it->kind == EV_N_STARRED) {
                stars++;
                if (stars > 1) ev_syntax_err(P->filename, it->line, "multiple starred expressions in assignment");
                ev_check_assign_target(P, it->u.op.a);
            } else {
                ev_check_assign_target(P, it);
            }
        }
        return;
    }
    default:
        ev_syntax_err(P->filename, t->line, "cannot assign to expression here");
    }
}

static EvNode *ev_parse_simple_stmt(EvParser *P)
{
    EvTok t = P->lex.cur;
    /* Soft keyword: `type Name[T] = expr` (PEP 695) */
    if (t.kind == EV_TOK_IDENT && t.len == 4 && memcmp(t.text, "type", 4) == 0) {
        EvTok nx = ev_lex_peek(&P->lex);
        if (nx.kind == EV_TOK_IDENT) {
            EvLexer saved = P->lex;
            ev_lex_step(&P->lex); /* consume 'type' */
            EvTok nm_tok = P->lex.cur;
            ev_lex_step(&P->lex); /* consume Name */
            int ok_ta = 0;
            if (P->lex.cur.kind == EV_TOK_ASSIGN) {
                ok_ta = 1;
            } else if (P->lex.cur.kind == EV_TOK_LBRACK) {
                int depth = 0;
                while (P->lex.cur.kind != EV_TOK_EOF) {
                    if (P->lex.cur.kind == EV_TOK_LBRACK) depth++;
                    else if (P->lex.cur.kind == EV_TOK_RBRACK) {
                        depth--;
                        if (depth == 0) { ev_lex_step(&P->lex); break; }
                    }
                    ev_lex_step(&P->lex);
                }
                if (P->lex.cur.kind == EV_TOK_ASSIGN) ok_ta = 1;
            }
            P->lex = saved;
            if (ok_ta) {
                ev_lex_step(&P->lex); /* consume 'type' */
                EvNode *nm_node = ev_name_node(nm_tok.text, nm_tok.line);
                nm_node->col = nm_tok.col;
                ev_lex_step(&P->lex); /* consume Name */
                ev_node_end(P, nm_node);
                int ntp = 0;
                EvTypeParam *tps = ev_parse_type_params(P, &ntp);
                ev_expect(P, EV_TOK_ASSIGN, "expected '=' in type alias");
                EvNode *val = ev_parse_expr(P);
                EvNode *ta = ev_node_at(EV_N_TYPE_ALIAS, t.line, t.col);
                ta->u.typealias.name_node = nm_node;
                ta->u.typealias.type_params = tps;
                ta->u.typealias.ntype_params = ntp;
                ta->u.typealias.val = val;
                ev_node_end(P, ta);
                return ta;
            }
        }
    }
    switch (t.kind) {
    case EV_TOK_PASS:
        ev_lex_step(&P->lex);
        { EvNode *n = ev_node_at(EV_N_PASS, t.line, t.col); ev_node_end(P, n); return n; }
    case EV_TOK_BREAK:
        ev_lex_step(&P->lex);
        { EvNode *n = ev_node_at(EV_N_BREAK, t.line, t.col); ev_node_end(P, n); return n; }
    case EV_TOK_CONTINUE:
        ev_lex_step(&P->lex);
        { EvNode *n = ev_node_at(EV_N_CONTINUE, t.line, t.col); ev_node_end(P, n); return n; }
    case EV_TOK_RETURN: {
        ev_lex_step(&P->lex);
        EvNode *n = ev_node_at(EV_N_RETURN, t.line, t.col);
        if (P->lex.cur.kind != EV_TOK_NEWLINE && P->lex.cur.kind != EV_TOK_SEMI && P->lex.cur.kind != EV_TOK_EOF) {
            n->u.op.a = ev_parse_expr_list(P, 1, 0);
        }
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_RAISE: {
        ev_lex_step(&P->lex);
        EvNode *n = ev_node_at(EV_N_RAISE, t.line, t.col);
        if (P->lex.cur.kind != EV_TOK_NEWLINE && P->lex.cur.kind != EV_TOK_SEMI && P->lex.cur.kind != EV_TOK_EOF) {
            n->u.op.a = ev_parse_expr(P);
            if (ev_match(P, EV_TOK_FROM)) {
                n->u.op.b = ev_parse_expr(P);
            }
        }
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_ASSERT: {
        ev_lex_step(&P->lex);
        EvNode *n = ev_node_at(EV_N_ASSERT, t.line, t.col);
        n->u.op.a = ev_parse_expr(P);
        if (ev_match(P, EV_TOK_COMMA)) {
            n->u.op.b = ev_parse_expr(P);
        }
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_DEL: {
        ev_lex_step(&P->lex);
        EvNodeVec targets = { NULL, 0, 0 };
        for (;;) {
            EvNode *tg = ev_parse_expr(P);
            ev_check_assign_target(P, tg);
            ev_nvec_push(&targets, tg);
            if (!ev_match(P, EV_TOK_COMMA)) break;
            if (P->lex.cur.kind == EV_TOK_NEWLINE || P->lex.cur.kind == EV_TOK_SEMI || P->lex.cur.kind == EV_TOK_EOF) break;
        }
        EvNode *n = ev_node_at(EV_N_DEL, t.line, t.col);
        n->u.seq.items = targets.items;
        n->u.seq.len = targets.len;
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_GLOBAL:
    case EV_TOK_NONLOCAL: {
        int is_glob = (t.kind == EV_TOK_GLOBAL);
        ev_lex_step(&P->lex);
        const char **ns = NULL;
        int len = 0, cap = 0;
        for (;;) {
            if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "invalid syntax");
            if (len == cap) {
                int ncap = cap ? cap * 2 : 4;
                const char **nn = (const char **)rt_alloc((size_t)ncap * sizeof(const char *));
                if (len > 0) memcpy(nn, ns, (size_t)len * sizeof(const char *));
                ns = nn;
                cap = ncap;
            }
            ns[len++] = P->lex.cur.text;
            ev_lex_step(&P->lex);
            if (!ev_match(P, EV_TOK_COMMA)) break;
        }
        EvNode *n = ev_node_at(is_glob ? EV_N_GLOBAL : EV_N_NONLOCAL, t.line, t.col);
        n->u.names.names = ns;
        n->u.names.len = len;
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_IMPORT: {
        ev_lex_step(&P->lex);
        EvAlias *als = NULL;
        int len = 0, cap = 0;
        for (;;) {
            if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "invalid syntax");
            int al_line = P->lex.cur.line, al_col = P->lex.cur.col;
            EvBuf mod;
            ev_buf_init(&mod);
            const char *first_part = P->lex.cur.text;
            ev_buf_puts(&mod, P->lex.cur.text, P->lex.cur.len);
            ev_lex_step(&P->lex);
            while (ev_match(P, EV_TOK_DOT)) {
                if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "invalid syntax");
                ev_buf_putc(&mod, '.');
                ev_buf_puts(&mod, P->lex.cur.text, P->lex.cur.len);
                ev_lex_step(&P->lex);
            }
            const char *asname = NULL;
            if (ev_match(P, EV_TOK_AS)) {
                if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "invalid syntax");
                asname = P->lex.cur.text;
                ev_lex_step(&P->lex);
            }
            if (len == cap) {
                int ncap = cap ? cap * 2 : 4;
                EvAlias *na = (EvAlias *)rt_alloc((size_t)ncap * sizeof(EvAlias));
                if (len > 0) memcpy(na, als, (size_t)len * sizeof(EvAlias));
                als = na;
                cap = ncap;
            }
            als[len].name = ev_strndup(mod.data, mod.len);
            als[len].asname = asname;
            als[len].bind_node = ev_name_node(asname ? asname : first_part, t.line);
            als[len].line = al_line;
            als[len].col = al_col;
            als[len].end_line = P->lex.last_end_line;
            als[len].end_col = P->lex.last_end_col;
            len++;
            if (!ev_match(P, EV_TOK_COMMA)) break;
        }
        EvNode *n = ev_node_at(EV_N_IMPORT, t.line, t.col);
        n->u.imp.aliases = als;
        n->u.imp.naliases = len;
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_FROM: {
        ev_lex_step(&P->lex);
        int level = 0;
        while (P->lex.cur.kind == EV_TOK_DOT || P->lex.cur.kind == EV_TOK_ELLIPSIS) {
            level += (P->lex.cur.kind == EV_TOK_ELLIPSIS) ? 3 : 1;
            ev_lex_step(&P->lex);
        }
        const char *mod_name = NULL;
        if (P->lex.cur.kind == EV_TOK_IDENT) {
            EvBuf mod;
            ev_buf_init(&mod);
            ev_buf_puts(&mod, P->lex.cur.text, P->lex.cur.len);
            ev_lex_step(&P->lex);
            while (ev_match(P, EV_TOK_DOT)) {
                if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "invalid syntax");
                ev_buf_putc(&mod, '.');
                ev_buf_puts(&mod, P->lex.cur.text, P->lex.cur.len);
                ev_lex_step(&P->lex);
            }
            mod_name = ev_strndup(mod.data, mod.len);
        }
        ev_expect(P, EV_TOK_IMPORT, "expected 'import'");
        EvNode *n = ev_node_at(EV_N_IMPORT_FROM, t.line, t.col);
        n->u.imp.level = level;
        n->u.imp.module = mod_name;
        if (ev_match(P, EV_TOK_STAR)) {
            n->u.imp.is_star = 1;
            ev_node_end(P, n);
            return n;
        }
        int paren = ev_match(P, EV_TOK_LPAREN);
        EvAlias *als = NULL;
        int len = 0, cap = 0;
        for (;;) {
            if (paren && P->lex.cur.kind == EV_TOK_RPAREN) break;
            if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "invalid syntax");
            int al_line = P->lex.cur.line, al_col = P->lex.cur.col;
            const char *nm = P->lex.cur.text;
            ev_lex_step(&P->lex);
            const char *asname = NULL;
            if (ev_match(P, EV_TOK_AS)) {
                if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "invalid syntax");
                asname = P->lex.cur.text;
                ev_lex_step(&P->lex);
            }
            if (len == cap) {
                int ncap = cap ? cap * 2 : 4;
                EvAlias *na = (EvAlias *)rt_alloc((size_t)ncap * sizeof(EvAlias));
                if (len > 0) memcpy(na, als, (size_t)len * sizeof(EvAlias));
                als = na;
                cap = ncap;
            }
            als[len].name = nm;
            als[len].asname = asname;
            als[len].bind_node = ev_name_node(asname ? asname : nm, t.line);
            als[len].line = al_line;
            als[len].col = al_col;
            als[len].end_line = P->lex.last_end_line;
            als[len].end_col = P->lex.last_end_col;
            len++;
            if (!ev_match(P, EV_TOK_COMMA)) break;
        }
        if (paren) ev_expect(P, EV_TOK_RPAREN, "expected ')'");
        n->u.imp.aliases = als;
        n->u.imp.naliases = len;
        ev_node_end(P, n);
        return n;
    }
    case EV_TOK_YIELD: {
        EvNode *yn = ev_parse_yield_expr(P);
        EvNode *n = ev_node_at(EV_N_EXPR_STMT, yn->line, yn->col);
        n->u.op.a = yn;
        ev_node_end(P, n);
        return n;
    }
    default: {
        EvNode *first = ev_parse_expr_list(P, 1, 0);
        /* Annotated assignment: target: ann [= val] */
        if (ev_match(P, EV_TOK_COLON)) {
            ev_check_assign_target(P, first);
            EvNode *ann = ev_parse_expr(P);
            EvNode *val = NULL;
            if (ev_match(P, EV_TOK_ASSIGN)) {
                val = (P->lex.cur.kind == EV_TOK_YIELD) ? ev_parse_yield_expr(P) : ev_parse_expr_list(P, 1, 0);
            }
            EvNode *n = ev_node_at(EV_N_ANNASSIGN, t.line, t.col);
            n->u.ann.target = first;
            n->u.ann.ann = ann;
            n->u.ann.val = val;
            n->u.ann.simple = (first->kind == EV_N_NAME && !first->paren) ? 1 : 0;
            ev_node_end(P, n);
            return n;
        }
        /* Augmented assignment */
        EvOp aug = ev_aug_op_of(P->lex.cur.kind);
        if (aug != (EvOp)0) {
            if (first->kind != EV_N_NAME && first->kind != EV_N_ATTR && first->kind != EV_N_SUBSCRIPT) {
                ev_syntax_err(P->filename, t.line, "illegal expression for augmented assignment");
            }
            ev_lex_step(&P->lex);
            EvNode *val = (P->lex.cur.kind == EV_TOK_YIELD) ? ev_parse_yield_expr(P) : ev_parse_expr_list(P, 1, 0);
            EvNode *n = ev_node_at(EV_N_AUGASSIGN, t.line, t.col);
            n->u.aug.op = aug;
            n->u.aug.target = first;
            n->u.aug.val = val;
            ev_node_end(P, n);
            return n;
        }
        /* Chained assignment: t1 = t2 = ... = val */
        if (P->lex.cur.kind == EV_TOK_ASSIGN) {
            EvNodeVec targets = { NULL, 0, 0 };
            ev_check_assign_target(P, first);
            ev_nvec_push(&targets, first);
            EvNode *rhs = NULL;
            while (ev_match(P, EV_TOK_ASSIGN)) {
                if (P->lex.cur.kind == EV_TOK_YIELD) {
                    rhs = ev_parse_yield_expr(P);
                    break;
                }
                EvNode *next = ev_parse_expr_list(P, 1, 0);
                if (P->lex.cur.kind == EV_TOK_ASSIGN) {
                    ev_check_assign_target(P, next);
                    ev_nvec_push(&targets, next);
                } else {
                    rhs = next;
                    break;
                }
            }
            EvNode *n = ev_node_at(EV_N_ASSIGN, t.line, t.col);
            n->u.assign.targets = targets.items;
            n->u.assign.ntargets = targets.len;
            n->u.assign.val = rhs;
            ev_node_end(P, n);
            return n;
        }
        if (first->kind == EV_N_STARRED) {
            ev_syntax_err(P->filename, first->line, "can't use starred expression here");
        }
        EvNode *n = ev_node_at(EV_N_EXPR_STMT, first->line, first->col);
        n->u.op.a = first;
        n->end_line = first->end_line;
        n->end_col = first->end_col;
        return n;
    }
    }
}

static void ev_parse_simple_stmts(EvParser *P, EvNodeVec *out)
{
    for (;;) {
        ev_nvec_push(out, ev_parse_simple_stmt(P));
        if (!ev_match(P, EV_TOK_SEMI)) break;
        if (P->lex.cur.kind == EV_TOK_NEWLINE || P->lex.cur.kind == EV_TOK_EOF) break;
    }
    if (P->lex.cur.kind == EV_TOK_NEWLINE) {
        ev_lex_step(&P->lex);
    } else if (P->lex.cur.kind != EV_TOK_EOF) {
        ev_syntax_err(P->filename, P->lex.cur.line, "invalid syntax");
    }
}

static EvNode *ev_parse_suite(EvParser *P)
{
    int line = P->lex.cur.line;
    EvNodeVec stmts = { NULL, 0, 0 };
    if (ev_match(P, EV_TOK_NEWLINE)) {
        if (P->lex.cur.kind != EV_TOK_INDENT) {
            ev_indent_err(P->filename, P->lex.cur.line, "expected an indented block");
        }
        ev_lex_step(&P->lex);
        while (P->lex.cur.kind != EV_TOK_DEDENT && P->lex.cur.kind != EV_TOK_EOF) {
            if (P->lex.cur.kind == EV_TOK_NEWLINE) { ev_lex_step(&P->lex); continue; }
            EvNode *st = ev_parse_stmt(P);
            if (st->kind == EV_N_SUITE) {
                for (int i = 0; i < st->u.seq.len; i++) ev_nvec_push(&stmts, st->u.seq.items[i]);
            } else {
                ev_nvec_push(&stmts, st);
            }
        }
        ev_expect(P, EV_TOK_DEDENT, "expected dedent");
    } else {
        ev_parse_simple_stmts(P, &stmts);
    }
    EvNode *s = ev_node(EV_N_SUITE, line);
    s->u.seq.items = stmts.items;
    s->u.seq.len = stmts.len;
    return s;
}

static EvNode *ev_parse_funcdef(EvParser *P, EvNodeVec *decos, int is_async)
{
    int line = P->lex.cur.line;
    int col = P->lex.cur.col;
    ev_expect(P, EV_TOK_DEF, "expected 'def'");
    if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "expected function name");
    const char *fname = P->lex.cur.text;
    ev_lex_step(&P->lex);
    int ntp = 0;
    EvTypeParam *tps = ev_parse_type_params(P, &ntp);
    ev_expect(P, EV_TOK_LPAREN, "expected '('");
    EvParams ps = ev_parse_params(P, EV_TOK_RPAREN, 1);
    ev_expect(P, EV_TOK_RPAREN, "expected ')'");
    EvNode *returns = NULL;
    if (ev_match(P, EV_TOK_ARROW)) {
        returns = ev_parse_expr(P);
    }
    ev_expect(P, EV_TOK_COLON, "expected ':'");
    EvNode *body = ev_parse_suite(P);
    EvNode *n = ev_node_at(EV_N_FUNCDEF, line, col);
    n->u.func.name = fname;
    n->u.func.bind_node = ev_name_node(fname, line);
    n->u.func.params = ps;
    n->u.func.body = body;
    n->u.func.decos = decos ? decos->items : NULL;
    n->u.func.ndecos = decos ? decos->len : 0;
    n->u.func.returns = returns;
    n->u.func.type_params = tps;
    n->u.func.ntype_params = ntp;
    n->u.func.is_lambda = 0;
    n->u.func.is_async = is_async;
    ev_node_end(P, n);
    return n;
}

static EvNode *ev_parse_classdef(EvParser *P, EvNodeVec *decos)
{
    int line = P->lex.cur.line;
    int col = P->lex.cur.col;
    ev_expect(P, EV_TOK_CLASS, "expected 'class'");
    if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "expected class name");
    const char *cname = P->lex.cur.text;
    ev_lex_step(&P->lex);
    int ntp = 0;
    EvTypeParam *tps = ev_parse_type_params(P, &ntp);
    EvCallArg *args = NULL;
    int nargs = 0;
    if (ev_match(P, EV_TOK_LPAREN)) {
        args = ev_parse_call_args(P, &nargs);
        ev_expect(P, EV_TOK_RPAREN, "expected ')'");
    }
    ev_expect(P, EV_TOK_COLON, "expected ':'");
    EvNode *body = ev_parse_suite(P);
    EvNode *n = ev_node_at(EV_N_CLASSDEF, line, col);
    n->u.cls.name = cname;
    n->u.cls.bind_node = ev_name_node(cname, line);
    n->u.cls.args = args;
    n->u.cls.nargs = nargs;
    n->u.cls.body = body;
    n->u.cls.decos = decos ? decos->items : NULL;
    n->u.cls.ndecos = decos ? decos->len : 0;
    n->u.cls.type_params = tps;
    n->u.cls.ntype_params = ntp;
    ev_node_end(P, n);
    return n;
}

static EvNode *ev_parse_if_tail(EvParser *P, int line, int col)
{
    EvNode *test = ev_parse_named_expr(P);
    ev_expect(P, EV_TOK_COLON, "expected ':'");
    EvNode *body = ev_parse_suite(P);
    EvNode *orelse = NULL;
    if (P->lex.cur.kind == EV_TOK_ELIF) {
        int el = P->lex.cur.line;
        int ec = P->lex.cur.col;
        ev_lex_step(&P->lex);
        EvNode *inner = ev_parse_if_tail(P, el, ec);
        EvNode *su = ev_node(EV_N_SUITE, el);
        EvNodeVec v = { NULL, 0, 0 };
        ev_nvec_push(&v, inner);
        su->u.seq.items = v.items;
        su->u.seq.len = v.len;
        orelse = su;
    } else if (ev_match(P, EV_TOK_ELSE)) {
        ev_expect(P, EV_TOK_COLON, "expected ':'");
        orelse = ev_parse_suite(P);
    }
    EvNode *n = ev_node_at(EV_N_IF, line, col);
    n->u.ifstmt.test = test;
    n->u.ifstmt.body = body;
    n->u.ifstmt.orelse = orelse;
    ev_node_end(P, n);
    return n;
}

static EvPattern *ev_pat_new(EvPatternKind kind, int line)
{
    EvPattern *p = (EvPattern *)rt_alloc(sizeof *p);
    memset(p, 0, sizeof *p);
    p->kind = kind;
    p->line = line;
    return p;
}

static EvPattern *ev_parse_pattern(EvParser *P);
static EvPattern *ev_parse_patterns(EvParser *P);

static EvPattern *ev_parse_pat_literal_or_val(EvParser *P, int allow_value)
{
    EvTok t = P->lex.cur;
    if (t.kind == EV_TOK_NONE) {
        ev_lex_step(&P->lex);
        EvPattern *p = ev_pat_new(EV_PAT_SINGLETON, t.line);
        p->u.lit = rt_val_none();
        return p;
    }
    if (t.kind == EV_TOK_TRUE || t.kind == EV_TOK_FALSE) {
        ev_lex_step(&P->lex);
        EvPattern *p = ev_pat_new(EV_PAT_SINGLETON, t.line);
        p->u.lit = rt_val_bool(t.kind == EV_TOK_TRUE);
        return p;
    }
    if (t.kind == EV_TOK_INT || t.kind == EV_TOK_FLOAT) {
        ev_lex_step(&P->lex);
        EvPattern *p = ev_pat_new(EV_PAT_LITERAL, t.line);
        p->u.lit = t.lit;
        return p;
    }
    if (t.kind == EV_TOK_MINUS) {
        ev_lex_step(&P->lex);
        EvTok nt = P->lex.cur;
        if (nt.kind != EV_TOK_INT && nt.kind != EV_TOK_FLOAT) {
            ev_syntax_err(P->filename, nt.line, "expected number literal after '-' in pattern");
        }
        ev_lex_step(&P->lex);
        EvPattern *p = ev_pat_new(EV_PAT_LITERAL, t.line);
        p->col = t.col;
        p->end_line = P->lex.last_end_line;
        p->end_col = P->lex.last_end_col;
        p->is_neg = 1;
        p->orig_lit = nt.lit;
        p->u.lit = rt_val_neg(nt.lit);
        return p;
    }
    if (t.kind == EV_TOK_STR || t.kind == EV_TOK_BYTES) {
        int is_b = (t.kind == EV_TOK_BYTES);
        EvBuf cat;
        ev_buf_init(&cat);
        ev_buf_puts(&cat, t.text, t.len);
        ev_lex_step(&P->lex);
        int multi = 0;
        while (P->lex.cur.kind == EV_TOK_STR || P->lex.cur.kind == EV_TOK_BYTES) {
            if ((P->lex.cur.kind == EV_TOK_BYTES) != is_b) {
                ev_syntax_err(P->filename, P->lex.cur.line, "cannot mix bytes and nonbytes literals");
            }
            multi = 1;
            ev_buf_puts(&cat, P->lex.cur.text, P->lex.cur.len);
            ev_lex_step(&P->lex);
        }
        EvPattern *p = ev_pat_new(EV_PAT_LITERAL, t.line);
        if (!multi) {
            p->u.lit = t.lit;
        } else {
            const char *cp = cat.len > 0 ? ev_strndup(cat.data, cat.len) : "";
            p->u.lit = is_b ? rt_bytes_lit(cp, (int64_t)cat.len) : rt_val_str((rt_str){ cp, (int64_t)cat.len });
        }
        return p;
    }
    if (allow_value && t.kind == EV_TOK_IDENT && ev_lex_peek(&P->lex).kind == EV_TOK_DOT) {
        EvNode *expr = ev_name_node(t.text, t.line);
        ev_lex_step(&P->lex);
        while (ev_match(P, EV_TOK_DOT)) {
            if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "expected attribute name in value pattern");
            EvNode *an = ev_node(EV_N_ATTR, P->lex.cur.line);
            an->u.attr.obj = expr;
            an->u.attr.attr = P->lex.cur.text;
            ev_lex_step(&P->lex);
            expr = an;
        }
        EvPattern *p = ev_pat_new(EV_PAT_VALUE, t.line);
        p->u.val_expr = expr;
        return p;
    }
    return NULL;
}

static EvPattern *ev_parse_seq_pat_items(EvParser *P, EvTokKind end_tok, int line)
{
    EvPattern **items = NULL;
    int len = 0, cap = 0;
    int star_idx = -1;
    EvNode *star_name = NULL;
    while (P->lex.cur.kind != end_tok && P->lex.cur.kind != EV_TOK_EOF) {
        if (len == cap) {
            int ncap = cap ? cap * 2 : 4;
            EvPattern **ni = (EvPattern **)rt_alloc((size_t)ncap * sizeof(EvPattern *));
            if (len > 0) memcpy(ni, items, (size_t)len * sizeof(EvPattern *));
            items = ni;
            cap = ncap;
        }
        if (ev_match(P, EV_TOK_STAR)) {
            if (star_idx >= 0) ev_syntax_err(P->filename, P->lex.cur.line, "multiple starred names in sequence pattern");
            if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "expected identifier after '*' in pattern");
            star_idx = len;
            if (!(P->lex.cur.len == 1 && P->lex.cur.text[0] == '_')) {
                star_name = ev_name_node(P->lex.cur.text, P->lex.cur.line);
            }
            EvPattern *sp = ev_pat_new(EV_PAT_WILD, P->lex.cur.line);
            ev_lex_step(&P->lex);
            items[len++] = sp;
        } else {
            items[len++] = ev_parse_pattern(P);
        }
        if (!ev_match(P, EV_TOK_COMMA)) break;
    }
    ev_expect(P, end_tok, end_tok == EV_TOK_RBRACK ? "expected ']'" : "expected ')'");
    EvPattern *p = ev_pat_new(EV_PAT_SEQ, line);
    p->u.seq.items = items;
    p->u.seq.nitems = len;
    p->u.seq.star_idx = star_idx;
    p->u.seq.star_name = star_name;
    return p;
}

static EvPattern *ev_parse_closed_pattern(EvParser *P)
{
    rt_nest_enter();
    EvTok t = P->lex.cur;
    EvPattern *lit = ev_parse_pat_literal_or_val(P, 0);
    if (lit) {
        rt_nest_leave();
        return lit;
    }
    if (t.kind == EV_TOK_LBRACK) {
        ev_lex_step(&P->lex);
        EvPattern *p = ev_parse_seq_pat_items(P, EV_TOK_RBRACK, t.line);
        rt_nest_leave();
        return p;
    }
    if (t.kind == EV_TOK_LPAREN) {
        ev_lex_step(&P->lex);
        if (ev_match(P, EV_TOK_RPAREN)) {
            EvPattern *p = ev_pat_new(EV_PAT_SEQ, t.line);
            p->u.seq.star_idx = -1;
            rt_nest_leave();
            return p;
        }
        if (P->lex.cur.kind == EV_TOK_STAR) {
            EvPattern *p = ev_parse_seq_pat_items(P, EV_TOK_RPAREN, t.line);
            rt_nest_leave();
            return p;
        }
        EvPattern *first = ev_parse_pattern(P);
        if (ev_match(P, EV_TOK_COMMA)) {
            EvPattern **items = (EvPattern **)rt_alloc(4 * sizeof(EvPattern *));
            int len = 0, cap = 4;
            int star_idx = -1;
            EvNode *star_name = NULL;
            items[len++] = first;
            while (P->lex.cur.kind != EV_TOK_RPAREN && P->lex.cur.kind != EV_TOK_EOF) {
                if (len == cap) {
                    int ncap = cap * 2;
                    EvPattern **ni = (EvPattern **)rt_alloc((size_t)ncap * sizeof(EvPattern *));
                    memcpy(ni, items, (size_t)len * sizeof(EvPattern *));
                    items = ni;
                    cap = ncap;
                }
                if (ev_match(P, EV_TOK_STAR)) {
                    if (star_idx >= 0) ev_syntax_err(P->filename, P->lex.cur.line, "multiple starred names in sequence pattern");
                    if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "expected identifier after '*' in pattern");
                    star_idx = len;
                    if (!(P->lex.cur.len == 1 && P->lex.cur.text[0] == '_')) {
                        star_name = ev_name_node(P->lex.cur.text, P->lex.cur.line);
                    }
                    items[len++] = ev_pat_new(EV_PAT_WILD, P->lex.cur.line);
                    ev_lex_step(&P->lex);
                } else {
                    items[len++] = ev_parse_pattern(P);
                }
                if (!ev_match(P, EV_TOK_COMMA)) break;
            }
            ev_expect(P, EV_TOK_RPAREN, "expected ')'");
            EvPattern *p = ev_pat_new(EV_PAT_SEQ, t.line);
            p->u.seq.items = items;
            p->u.seq.nitems = len;
            p->u.seq.star_idx = star_idx;
            p->u.seq.star_name = star_name;
            rt_nest_leave();
            return p;
        }
        ev_expect(P, EV_TOK_RPAREN, "expected ')'");
        rt_nest_leave();
        return first;
    }
    if (t.kind == EV_TOK_LBRACE) {
        ev_lex_step(&P->lex);
        EvPattern **keys = NULL, **vals = NULL;
        int len = 0, cap = 0;
        EvNode *rest_name = NULL;
        while (P->lex.cur.kind != EV_TOK_RBRACE && P->lex.cur.kind != EV_TOK_EOF) {
            if (ev_match(P, EV_TOK_DSTAR)) {
                if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "expected identifier after '**' in mapping pattern");
                if (P->lex.cur.len == 1 && P->lex.cur.text[0] == '_') {
                    ev_syntax_err(P->filename, P->lex.cur.line, "wildcard makes remaining patterns unreachable");
                }
                rest_name = ev_name_node(P->lex.cur.text, P->lex.cur.line);
                ev_lex_step(&P->lex);
                ev_match(P, EV_TOK_COMMA);
                if (P->lex.cur.kind != EV_TOK_RBRACE) {
                    ev_syntax_err(P->filename, P->lex.cur.line, "mapping pattern '**' must be last");
                }
                break;
            }
            EvPattern *kp = ev_parse_pat_literal_or_val(P, 1);
            if (!kp) ev_syntax_err(P->filename, P->lex.cur.line, "mapping pattern keys may only match literals and attribute lookups");
            ev_expect(P, EV_TOK_COLON, "expected ':' in mapping pattern");
            EvPattern *vp = ev_parse_pattern(P);
            if (len == cap) {
                int ncap = cap ? cap * 2 : 4;
                EvPattern **nk = (EvPattern **)rt_alloc((size_t)ncap * sizeof(EvPattern *));
                EvPattern **nv = (EvPattern **)rt_alloc((size_t)ncap * sizeof(EvPattern *));
                if (len > 0) {
                    memcpy(nk, keys, (size_t)len * sizeof(EvPattern *));
                    memcpy(nv, vals, (size_t)len * sizeof(EvPattern *));
                }
                keys = nk;
                vals = nv;
                cap = ncap;
            }
            keys[len] = kp;
            vals[len] = vp;
            len++;
            if (!ev_match(P, EV_TOK_COMMA)) break;
        }
        ev_expect(P, EV_TOK_RBRACE, "expected '}'");
        EvPattern *p = ev_pat_new(EV_PAT_MAPPING, t.line);
        p->u.map.keys = keys;
        p->u.map.vals = vals;
        p->u.map.npairs = len;
        p->u.map.rest_name = rest_name;
        rt_nest_leave();
        return p;
    }
    if (t.kind == EV_TOK_IDENT) {
        EvNode *expr = ev_name_node(t.text, t.line);
        int has_dot = 0;
        ev_lex_step(&P->lex);
        while (ev_match(P, EV_TOK_DOT)) {
            has_dot = 1;
            if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "expected attribute name in pattern");
            EvNode *an = ev_node(EV_N_ATTR, P->lex.cur.line);
            an->u.attr.obj = expr;
            an->u.attr.attr = P->lex.cur.text;
            ev_lex_step(&P->lex);
            expr = an;
        }
        if (ev_match(P, EV_TOK_LPAREN)) {
            EvPattern **pos = NULL;
            int npos = 0, pcap = 0;
            const char **kwn = NULL;
            EvPattern **kwp = NULL;
            int nkw = 0, kwcap = 0;
            int seen_kw = 0;
            while (P->lex.cur.kind != EV_TOK_RPAREN && P->lex.cur.kind != EV_TOK_EOF) {
                if (P->lex.cur.kind == EV_TOK_IDENT && ev_lex_peek(&P->lex).kind == EV_TOK_ASSIGN) {
                    seen_kw = 1;
                    const char *kn = P->lex.cur.text;
                    int kline = P->lex.cur.line;
                    for (int k = 0; k < nkw; k++) {
                        if (strcmp(kwn[k], kn) == 0) {
                            ev_syntax_err(P->filename, kline, "attribute name repeated in class pattern");
                        }
                    }
                    ev_lex_step(&P->lex);
                    ev_lex_step(&P->lex);
                    EvPattern *kp = ev_parse_pattern(P);
                    if (nkw == kwcap) {
                        int ncap = kwcap ? kwcap * 2 : 4;
                        const char **nn = (const char **)rt_alloc((size_t)ncap * sizeof(const char *));
                        EvPattern **np = (EvPattern **)rt_alloc((size_t)ncap * sizeof(EvPattern *));
                        if (nkw > 0) {
                            memcpy(nn, kwn, (size_t)nkw * sizeof(const char *));
                            memcpy(np, kwp, (size_t)nkw * sizeof(EvPattern *));
                        }
                        kwn = nn;
                        kwp = np;
                        kwcap = ncap;
                    }
                    kwn[nkw] = kn;
                    kwp[nkw] = kp;
                    nkw++;
                } else {
                    if (seen_kw) {
                        ev_syntax_err(P->filename, P->lex.cur.line, "positional patterns follow keyword patterns");
                    }
                    EvPattern *pp = ev_parse_pattern(P);
                    if (npos == pcap) {
                        int ncap = pcap ? pcap * 2 : 4;
                        EvPattern **np = (EvPattern **)rt_alloc((size_t)ncap * sizeof(EvPattern *));
                        if (npos > 0) memcpy(np, pos, (size_t)npos * sizeof(EvPattern *));
                        pos = np;
                        pcap = ncap;
                    }
                    pos[npos++] = pp;
                }
                if (!ev_match(P, EV_TOK_COMMA)) break;
            }
            ev_expect(P, EV_TOK_RPAREN, "expected ')'");
            EvPattern *p = ev_pat_new(EV_PAT_CLASS, t.line);
            p->u.cls.cls_expr = expr;
            p->u.cls.pos = pos;
            p->u.cls.npos = npos;
            p->u.cls.kw_names = kwn;
            p->u.cls.kw_pats = kwp;
            p->u.cls.nkw = nkw;
            rt_nest_leave();
            return p;
        }
        if (has_dot) {
            EvPattern *p = ev_pat_new(EV_PAT_VALUE, t.line);
            p->u.val_expr = expr;
            rt_nest_leave();
            return p;
        }
        if (t.len == 1 && t.text[0] == '_') {
            rt_nest_leave();
            return ev_pat_new(EV_PAT_WILD, t.line);
        }
        EvPattern *p = ev_pat_new(EV_PAT_CAPTURE, t.line);
        p->u.name_node = expr;
        rt_nest_leave();
        return p;
    }
    rt_nest_leave();
    ev_syntax_err(P->filename, t.line, "invalid syntax in pattern");
}

static EvPattern *ev_parse_or_pattern(EvParser *P)
{
    EvPattern *first = ev_parse_closed_pattern(P);
    if (P->lex.cur.kind != EV_TOK_PIPE) return first;
    EvPattern **alts = (EvPattern **)rt_alloc(4 * sizeof(EvPattern *));
    int len = 0, cap = 4;
    alts[len++] = first;
    while (ev_match(P, EV_TOK_PIPE)) {
        if (len == cap) {
            int ncap = cap * 2;
            EvPattern **na = (EvPattern **)rt_alloc((size_t)ncap * sizeof(EvPattern *));
            memcpy(na, alts, (size_t)len * sizeof(EvPattern *));
            alts = na;
            cap = ncap;
        }
        alts[len++] = ev_parse_closed_pattern(P);
    }
    EvPattern *p = ev_pat_new(EV_PAT_OR, first->line);
    p->u.orp.alts = alts;
    p->u.orp.nalts = len;
    return p;
}

static EvPattern *ev_parse_pattern(EvParser *P)
{
    EvPattern *p = ev_parse_or_pattern(P);
    if (ev_match(P, EV_TOK_AS)) {
        if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "expected identifier after 'as'");
        if (P->lex.cur.len == 1 && P->lex.cur.text[0] == '_') {
            ev_syntax_err(P->filename, P->lex.cur.line, "cannot use '_' as target");
        }
        EvPattern *ap = ev_pat_new(EV_PAT_AS, p->line);
        ap->u.asp.inner = p;
        ap->u.asp.name_node = ev_name_node(P->lex.cur.text, P->lex.cur.line);
        ev_lex_step(&P->lex);
        return ap;
    }
    return p;
}

static EvPattern *ev_parse_patterns(EvParser *P)
{
    int line = P->lex.cur.line;
    int has_star = 0;
    EvPattern *first = NULL;
    int star_idx = -1;
    EvNode *star_name = NULL;
    if (ev_match(P, EV_TOK_STAR)) {
        has_star = 1;
        star_idx = 0;
        if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "expected identifier after '*' in pattern");
        if (!(P->lex.cur.len == 1 && P->lex.cur.text[0] == '_')) {
            star_name = ev_name_node(P->lex.cur.text, P->lex.cur.line);
        }
        first = ev_pat_new(EV_PAT_WILD, P->lex.cur.line);
        ev_lex_step(&P->lex);
    } else {
        first = ev_parse_pattern(P);
    }
    if (!has_star && P->lex.cur.kind != EV_TOK_COMMA) return first;
    EvPattern **items = (EvPattern **)rt_alloc(4 * sizeof(EvPattern *));
    int len = 0, cap = 4;
    items[len++] = first;
    while (ev_match(P, EV_TOK_COMMA)) {
        if (P->lex.cur.kind == EV_TOK_COLON || P->lex.cur.kind == EV_TOK_IF) break;
        if (len == cap) {
            int ncap = cap * 2;
            EvPattern **ni = (EvPattern **)rt_alloc((size_t)ncap * sizeof(EvPattern *));
            memcpy(ni, items, (size_t)len * sizeof(EvPattern *));
            items = ni;
            cap = ncap;
        }
        if (ev_match(P, EV_TOK_STAR)) {
            if (star_idx >= 0) ev_syntax_err(P->filename, P->lex.cur.line, "multiple starred names in sequence pattern");
            if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "expected identifier after '*' in pattern");
            star_idx = len;
            if (!(P->lex.cur.len == 1 && P->lex.cur.text[0] == '_')) {
                star_name = ev_name_node(P->lex.cur.text, P->lex.cur.line);
            }
            items[len++] = ev_pat_new(EV_PAT_WILD, P->lex.cur.line);
            ev_lex_step(&P->lex);
        } else {
            items[len++] = ev_parse_pattern(P);
        }
    }
    EvPattern *p = ev_pat_new(EV_PAT_SEQ, line);
    p->u.seq.items = items;
    p->u.seq.nitems = len;
    p->u.seq.star_idx = star_idx;
    p->u.seq.star_name = star_name;
    return p;
}

static void ev_pat_check_names(EvParser *P, EvPattern *pat, const char ***names, int *len, int *cap)
{
    if (!pat) return;
    switch (pat->kind) {
    case EV_PAT_CAPTURE: {
        const char *nm = pat->u.name_node->u.name.id;
        for (int i = 0; i < *len; i++) {
            if (strcmp((*names)[i], nm) == 0) {
                ev_syntax_err(P->filename, pat->line, "multiple assignments to name in pattern");
            }
        }
        if (*len == *cap) {
            int ncap = *cap ? (*cap * 2) : 4;
            const char **nn = (const char **)rt_alloc((size_t)ncap * sizeof(const char *));
            if (*len > 0) memcpy(nn, *names, (size_t)(*len) * sizeof(const char *));
            *names = nn;
            *cap = ncap;
        }
        (*names)[(*len)++] = nm;
        return;
    }
    case EV_PAT_AS: {
        ev_pat_check_names(P, pat->u.asp.inner, names, len, cap);
        const char *nm = pat->u.asp.name_node->u.name.id;
        for (int i = 0; i < *len; i++) {
            if (strcmp((*names)[i], nm) == 0) {
                ev_syntax_err(P->filename, pat->line, "multiple assignments to name in pattern");
            }
        }
        if (*len == *cap) {
            int ncap = *cap ? (*cap * 2) : 4;
            const char **nn = (const char **)rt_alloc((size_t)ncap * sizeof(const char *));
            if (*len > 0) memcpy(nn, *names, (size_t)(*len) * sizeof(const char *));
            *names = nn;
            *cap = ncap;
        }
        (*names)[(*len)++] = nm;
        return;
    }
    case EV_PAT_OR: {
        const char **first_names = NULL;
        int first_len = 0, first_cap = 0;
        for (int i = 0; i < pat->u.orp.nalts; i++) {
            const char **an = NULL;
            int al = 0, ac = 0;
            ev_pat_check_names(P, pat->u.orp.alts[i], &an, &al, &ac);
            if (i == 0) {
                first_names = an;
                first_len = al;
                first_cap = ac;
            } else {
                if (al != first_len) {
                    ev_syntax_err(P->filename, pat->u.orp.alts[i]->line, "alternative patterns bind different names");
                }
                for (int k = 0; k < al; k++) {
                    int found = 0;
                    for (int j = 0; j < first_len; j++) {
                        if (strcmp(an[k], first_names[j]) == 0) { found = 1; break; }
                    }
                    if (!found) ev_syntax_err(P->filename, pat->u.orp.alts[i]->line, "alternative patterns bind different names");
                }
            }
        }
        (void)first_cap;
        for (int j = 0; j < first_len; j++) {
            const char *nm = first_names[j];
            for (int i = 0; i < *len; i++) {
                if (strcmp((*names)[i], nm) == 0) {
                    ev_syntax_err(P->filename, pat->line, "multiple assignments to name in pattern");
                }
            }
            if (*len == *cap) {
                int ncap = *cap ? (*cap * 2) : 4;
                const char **nn = (const char **)rt_alloc((size_t)ncap * sizeof(const char *));
                if (*len > 0) memcpy(nn, *names, (size_t)(*len) * sizeof(const char *));
                *names = nn;
                *cap = ncap;
            }
            (*names)[(*len)++] = nm;
        }
        return;
    }
    case EV_PAT_SEQ:
        for (int i = 0; i < pat->u.seq.nitems; i++) {
            if (i == pat->u.seq.star_idx) {
                if (pat->u.seq.star_name) {
                    const char *nm = pat->u.seq.star_name->u.name.id;
                    for (int k = 0; k < *len; k++) {
                        if (strcmp((*names)[k], nm) == 0) ev_syntax_err(P->filename, pat->line, "multiple assignments to name in pattern");
                    }
                    if (*len == *cap) {
                        int ncap = *cap ? (*cap * 2) : 4;
                        const char **nn = (const char **)rt_alloc((size_t)ncap * sizeof(const char *));
                        if (*len > 0) memcpy(nn, *names, (size_t)(*len) * sizeof(const char *));
                        *names = nn;
                        *cap = ncap;
                    }
                    (*names)[(*len)++] = nm;
                }
            } else {
                ev_pat_check_names(P, pat->u.seq.items[i], names, len, cap);
            }
        }
        return;
    case EV_PAT_MAPPING:
        for (int i = 0; i < pat->u.map.npairs; i++) {
            ev_pat_check_names(P, pat->u.map.vals[i], names, len, cap);
        }
        if (pat->u.map.rest_name) {
            const char *nm = pat->u.map.rest_name->u.name.id;
            for (int k = 0; k < *len; k++) {
                if (strcmp((*names)[k], nm) == 0) ev_syntax_err(P->filename, pat->line, "multiple assignments to name in pattern");
            }
            if (*len == *cap) {
                int ncap = *cap ? (*cap * 2) : 4;
                const char **nn = (const char **)rt_alloc((size_t)ncap * sizeof(const char *));
                if (*len > 0) memcpy(nn, *names, (size_t)(*len) * sizeof(const char *));
                *names = nn;
                *cap = ncap;
            }
            (*names)[(*len)++] = nm;
        }
        return;
    case EV_PAT_CLASS:
        for (int i = 0; i < pat->u.cls.npos; i++) ev_pat_check_names(P, pat->u.cls.pos[i], names, len, cap);
        for (int i = 0; i < pat->u.cls.nkw; i++) ev_pat_check_names(P, pat->u.cls.kw_pats[i], names, len, cap);
        return;
    default:
        return;
    }
}

static int ev_is_match_stmt(EvParser *P)
{
    if (P->lex.cur.kind != EV_TOK_IDENT || P->lex.cur.len != 5 || memcmp(P->lex.cur.text, "match", 5) != 0) {
        return 0;
    }
    EvLexer saved = P->lex;
    ev_lex_step(&P->lex);
    EvTokKind first = P->lex.cur.kind;
    if (first == EV_TOK_COLON || first == EV_TOK_ASSIGN || first == EV_TOK_NEWLINE ||
        first == EV_TOK_SEMI || first == EV_TOK_EOF || ev_aug_op_of(first) != (EvOp)0) {
        P->lex = saved;
        return 0;
    }
    int depth = 0;
    int saw_assign = 0;
    EvTokKind last = EV_TOK_EOF;
    while (P->lex.cur.kind != EV_TOK_EOF) {
        EvTokKind k = P->lex.cur.kind;
        if (depth == 0 && (k == EV_TOK_NEWLINE || k == EV_TOK_SEMI)) break;
        if (k == EV_TOK_LPAREN || k == EV_TOK_LBRACK || k == EV_TOK_LBRACE) depth++;
        else if ((k == EV_TOK_RPAREN || k == EV_TOK_RBRACK || k == EV_TOK_RBRACE) && depth > 0) depth--;
        else if (depth == 0 && (k == EV_TOK_ASSIGN || ev_aug_op_of(k) != (EvOp)0)) saw_assign = 1;
        if (depth == 0) last = k;
        ev_lex_step(&P->lex);
    }
    P->lex = saved;
    return (!saw_assign && last == EV_TOK_COLON);
}

static EvNode *ev_parse_match(EvParser *P)
{
    int line = P->lex.cur.line;
    int col = P->lex.cur.col;
    ev_lex_step(&P->lex); /* consume 'match' */
    EvNode *subject = ev_parse_expr_list(P, 1, 0);
    ev_expect(P, EV_TOK_COLON, "expected ':'");
    ev_expect(P, EV_TOK_NEWLINE, "expected newline after 'match' header");
    ev_expect(P, EV_TOK_INDENT, "expected an indented block after 'match' statement");
    EvMatchCase *cases = NULL;
    int ncases = 0, cap = 0;
    while (P->lex.cur.kind != EV_TOK_DEDENT && P->lex.cur.kind != EV_TOK_EOF) {
        if (ev_match(P, EV_TOK_NEWLINE)) continue;
        if (P->lex.cur.kind != EV_TOK_IDENT || P->lex.cur.len != 4 || memcmp(P->lex.cur.text, "case", 4) != 0) {
            ev_syntax_err(P->filename, P->lex.cur.line, "expected 'case' in match statement");
        }
        ev_lex_step(&P->lex);
        EvPattern *pat = ev_parse_patterns(P);
        const char **pnames = NULL;
        int plen = 0, pcap = 0;
        ev_pat_check_names(P, pat, &pnames, &plen, &pcap);
        EvNode *guard = NULL;
        if (ev_match(P, EV_TOK_IF)) {
            guard = ev_parse_named_expr(P);
        }
        ev_expect(P, EV_TOK_COLON, "expected ':'");
        EvNode *body = ev_parse_suite(P);
        if (ncases == cap) {
            int ncap = cap ? cap * 2 : 4;
            EvMatchCase *nc = (EvMatchCase *)rt_alloc((size_t)ncap * sizeof(EvMatchCase));
            if (ncases > 0) memcpy(nc, cases, (size_t)ncases * sizeof(EvMatchCase));
            cases = nc;
            cap = ncap;
        }
        cases[ncases].pat = pat;
        cases[ncases].guard = guard;
        cases[ncases].body = body;
        ncases++;
    }
    ev_expect(P, EV_TOK_DEDENT, "expected dedent after match block");
    if (ncases == 0) ev_syntax_err(P->filename, line, "match statement requires at least one case");
    EvNode *n = ev_node_at(EV_N_MATCH, line, col);
    n->u.matchstmt.subject = subject;
    n->u.matchstmt.cases = cases;
    n->u.matchstmt.ncases = ncases;
    ev_node_end(P, n);
    return n;
}

static EvNode *ev_parse_for_stmt(EvParser *P, int line, int col, int is_async)
{
    ev_expect(P, EV_TOK_FOR, "expected 'for'");
    EvNode *target = ev_parse_for_target(P);
    ev_expect(P, EV_TOK_IN, "expected 'in' in for statement");
    EvNode *iter = ev_parse_expr_list(P, 1, 0);
    ev_expect(P, EV_TOK_COLON, "expected ':'");
    EvNode *body = ev_parse_suite(P);
    EvNode *orelse = NULL;
    if (ev_match(P, EV_TOK_ELSE)) {
        ev_expect(P, EV_TOK_COLON, "expected ':'");
        orelse = ev_parse_suite(P);
    }
    EvNode *res = ev_node_at(is_async ? EV_N_ASYNC_FOR : EV_N_FOR, line, col);
    res->u.forstmt.target = target;
    res->u.forstmt.iter = iter;
    res->u.forstmt.body = body;
    res->u.forstmt.orelse = orelse;
    ev_node_end(P, res);
    return res;
}

static EvNode *ev_parse_with_stmt(EvParser *P, int line, int col, int is_async)
{
    ev_expect(P, EV_TOK_WITH, "expected 'with'");
    EvWithItem *items = NULL;
    int ni = 0, cap = 0;
    int paren_with = 0;
    if (P->lex.cur.kind == EV_TOK_LPAREN) {
        EvLexer saved = P->lex;
        ev_lex_step(&P->lex);
        int depth = 1;
        int has_as_or_comma = 0;
        while (P->lex.cur.kind != EV_TOK_EOF && depth > 0) {
            if (P->lex.cur.kind == EV_TOK_LPAREN || P->lex.cur.kind == EV_TOK_LBRACK || P->lex.cur.kind == EV_TOK_LBRACE) depth++;
            else if (P->lex.cur.kind == EV_TOK_RPAREN || P->lex.cur.kind == EV_TOK_RBRACK || P->lex.cur.kind == EV_TOK_RBRACE) depth--;
            else if (depth == 1 && (P->lex.cur.kind == EV_TOK_AS || P->lex.cur.kind == EV_TOK_COMMA)) has_as_or_comma = 1;
            ev_lex_step(&P->lex);
        }
        int followed_by_colon = (P->lex.cur.kind == EV_TOK_COLON);
        P->lex = saved;
        if (has_as_or_comma && followed_by_colon) {
            ev_lex_step(&P->lex);
            paren_with = 1;
        }
    }
    for (;;) {
        if (paren_with && P->lex.cur.kind == EV_TOK_RPAREN) break;
        EvNode *ctx = ev_parse_expr(P);
        EvNode *target = NULL;
        if (ev_match(P, EV_TOK_AS)) {
            target = ev_parse_expr(P);
            ev_check_assign_target(P, target);
        }
        if (ni == cap) {
            int ncap = cap ? cap * 2 : 2;
            EvWithItem *nwi = (EvWithItem *)rt_alloc((size_t)ncap * sizeof(EvWithItem));
            if (ni > 0) memcpy(nwi, items, (size_t)ni * sizeof(EvWithItem));
            items = nwi;
            cap = ncap;
        }
        items[ni].ctx = ctx;
        items[ni].target = target;
        ni++;
        if (!ev_match(P, EV_TOK_COMMA)) break;
    }
    if (paren_with) ev_expect(P, EV_TOK_RPAREN, "expected ')'");
    ev_expect(P, EV_TOK_COLON, "expected ':'");
    EvNode *body = ev_parse_suite(P);
    EvNode *res = ev_node_at(is_async ? EV_N_ASYNC_WITH : EV_N_WITH, line, col);
    res->u.withstmt.items = items;
    res->u.withstmt.nitems = ni;
    res->u.withstmt.body = body;
    ev_node_end(P, res);
    return res;
}

static EvNode *ev_parse_stmt(EvParser *P)
{
    rt_nest_enter();
    EvTok t = P->lex.cur;
    EvNode *res = NULL;

    /* Soft keyword `match <subject>:` */
    if (ev_is_match_stmt(P)) {
        res = ev_parse_match(P);
        rt_nest_leave();
        return res;
    }

    switch (t.kind) {
    case EV_TOK_ASYNC:
        ev_lex_step(&P->lex);
        if (P->lex.cur.kind == EV_TOK_DEF) {
            res = ev_parse_funcdef(P, NULL, 1);
            res->line = t.line;
            res->col = t.col;
        } else if (P->lex.cur.kind == EV_TOK_FOR) {
            res = ev_parse_for_stmt(P, t.line, t.col, 1);
        } else if (P->lex.cur.kind == EV_TOK_WITH) {
            res = ev_parse_with_stmt(P, t.line, t.col, 1);
        } else {
            rt_nest_leave();
            ev_syntax_err(P->filename, P->lex.cur.line, "expected 'def', 'for', or 'with' after 'async'");
        }
        break;
    case EV_TOK_IF:
        ev_lex_step(&P->lex);
        res = ev_parse_if_tail(P, t.line, t.col);
        break;
    case EV_TOK_WHILE: {
        ev_lex_step(&P->lex);
        EvNode *test = ev_parse_named_expr(P);
        ev_expect(P, EV_TOK_COLON, "expected ':'");
        EvNode *body = ev_parse_suite(P);
        EvNode *orelse = NULL;
        if (ev_match(P, EV_TOK_ELSE)) {
            ev_expect(P, EV_TOK_COLON, "expected ':'");
            orelse = ev_parse_suite(P);
        }
        res = ev_node_at(EV_N_WHILE, t.line, t.col);
        res->u.ifstmt.test = test;
        res->u.ifstmt.body = body;
        res->u.ifstmt.orelse = orelse;
        ev_node_end(P, res);
        break;
    }
    case EV_TOK_FOR: {
        res = ev_parse_for_stmt(P, t.line, t.col, 0);
        break;
    }
    case EV_TOK_TRY: {
        ev_lex_step(&P->lex);
        ev_expect(P, EV_TOK_COLON, "expected ':'");
        EvNode *body = ev_parse_suite(P);
        EvHandler *hs = NULL;
        int nh = 0, cap = 0;
        int seen_bare = 0;
        int seen_star = -1;
        while (P->lex.cur.kind == EV_TOK_EXCEPT) {
            int eline = P->lex.cur.line;
            int ecol = P->lex.cur.col;
            ev_lex_step(&P->lex);
            int cur_star = 0;
            if (ev_match(P, EV_TOK_STAR)) {
                cur_star = 1;
            }
            if (seen_star == -1) seen_star = cur_star;
            else if (seen_star != cur_star) {
                rt_nest_leave();
                ev_syntax_err(P->filename, eline, "cannot have both 'except' and 'except*' on the same 'try'");
            }
            if (seen_bare) ev_syntax_err(P->filename, eline, "default 'except:' must be last");
            EvNode *etype = NULL;
            const char *ename = NULL;
            EvNode *enode = NULL;
            if (P->lex.cur.kind != EV_TOK_COLON) {
                etype = ev_parse_expr(P);
                if (ev_match(P, EV_TOK_AS)) {
                    if (P->lex.cur.kind != EV_TOK_IDENT) ev_syntax_err(P->filename, P->lex.cur.line, "expected identifier after 'as'");
                    ename = P->lex.cur.text;
                    enode = ev_name_node(ename, P->lex.cur.line);
                    ev_lex_step(&P->lex);
                }
            } else {
                if (cur_star) {
                    rt_nest_leave();
                    ev_syntax_err(P->filename, eline, "expected one or more exception types");
                }
                seen_bare = 1;
            }
            ev_expect(P, EV_TOK_COLON, "expected ':'");
            EvNode *hbody = ev_parse_suite(P);
            if (nh == cap) {
                int ncap = cap ? cap * 2 : 4;
                EvHandler *nha = (EvHandler *)rt_alloc((size_t)ncap * sizeof(EvHandler));
                if (nh > 0) memcpy(nha, hs, (size_t)nh * sizeof(EvHandler));
                hs = nha;
                cap = ncap;
            }
            hs[nh].type = etype;
            hs[nh].name = ename;
            hs[nh].name_node = enode;
            hs[nh].body = hbody;
            hs[nh].line = eline;
            hs[nh].col = ecol;
            hs[nh].end_line = P->lex.last_end_line;
            hs[nh].end_col = P->lex.last_end_col;
            nh++;
        }
        EvNode *orelse = NULL;
        if (ev_match(P, EV_TOK_ELSE)) {
            if (nh == 0) ev_syntax_err(P->filename, P->lex.cur.line, "expected 'except' or 'finally' block");
            ev_expect(P, EV_TOK_COLON, "expected ':'");
            orelse = ev_parse_suite(P);
        }
        EvNode *finalbody = NULL;
        if (ev_match(P, EV_TOK_FINALLY)) {
            ev_expect(P, EV_TOK_COLON, "expected ':'");
            finalbody = ev_parse_suite(P);
        }
        if (nh == 0 && !finalbody) {
            ev_syntax_err(P->filename, t.line, "expected 'except' or 'finally' block");
        }
        res = ev_node_at(EV_N_TRY, t.line, t.col);
        res->u.trystmt.body = body;
        res->u.trystmt.handlers = hs;
        res->u.trystmt.nhandlers = nh;
        res->u.trystmt.orelse = orelse;
        res->u.trystmt.finalbody = finalbody;
        res->u.trystmt.is_star = (seen_star == 1) ? 1 : 0;
        ev_node_end(P, res);
        break;
    }
    case EV_TOK_WITH: {
        res = ev_parse_with_stmt(P, t.line, t.col, 0);
        break;
    }
    case EV_TOK_AT: {
        EvNodeVec decos = { NULL, 0, 0 };
        while (ev_match(P, EV_TOK_AT)) {
            ev_nvec_push(&decos, ev_parse_named_expr(P));
            ev_expect(P, EV_TOK_NEWLINE, "expected newline after decorator");
        }
        if (P->lex.cur.kind == EV_TOK_DEF) {
            res = ev_parse_funcdef(P, &decos, 0);
        } else if (P->lex.cur.kind == EV_TOK_CLASS) {
            res = ev_parse_classdef(P, &decos);
        } else if (P->lex.cur.kind == EV_TOK_ASYNC) {
            int al = P->lex.cur.line, ac = P->lex.cur.col;
            ev_lex_step(&P->lex);
            res = ev_parse_funcdef(P, &decos, 1);
            res->line = al;
            res->col = ac;
        } else {
            ev_syntax_err(P->filename, P->lex.cur.line, "expected 'def' or 'class' after decorator");
        }
        break;
    }
    case EV_TOK_DEF:
        res = ev_parse_funcdef(P, NULL, 0);
        break;
    case EV_TOK_CLASS:
        res = ev_parse_classdef(P, NULL);
        break;
    default: {
        EvNodeVec stmts = { NULL, 0, 0 };
        ev_parse_simple_stmts(P, &stmts);
        if (stmts.len == 1) {
            res = stmts.items[0];
        } else {
            res = ev_node(EV_N_SUITE, t.line);
            res->u.seq.items = stmts.items;
            res->u.seq.len = stmts.len;
        }
        break;
    }
    }
    rt_nest_leave();
    return res;
}

static EvNode *ev_parse_source(const char *src, size_t len, const char *filename, int mode)
{
    EvParser P;
    P.filename = filename;
    ev_lex_init(&P.lex, src, len, filename, mode);

    if (mode == EV_MODE_EVAL) {
        if (P.lex.cur.kind == EV_TOK_EOF) {
            ev_syntax_err(filename, 1, "invalid syntax");
        }
        EvNode *expr = ev_parse_expr_list(&P, 0, 0);
        if (P.lex.cur.kind != EV_TOK_EOF) {
            ev_syntax_err(filename, P.lex.cur.line, "invalid syntax");
        }
        return expr;
    }

    EvNodeVec stmts = { NULL, 0, 0 };
    while (P.lex.cur.kind != EV_TOK_EOF) {
        if (P.lex.cur.kind == EV_TOK_NEWLINE) {
            ev_lex_step(&P.lex);
            continue;
        }
        EvNode *st = ev_parse_stmt(&P);
        if (st->kind == EV_N_SUITE) {
            for (int i = 0; i < st->u.seq.len; i++) ev_nvec_push(&stmts, st->u.seq.items[i]);
        } else {
            ev_nvec_push(&stmts, st);
        }
    }
    EvNode *mod = ev_node(EV_N_SUITE, 1);
    mod->u.seq.items = stmts.items;
    mod->u.seq.len = stmts.len;
    return mod;
}

/* =========================================================================
 * Stage 3: Scope & Symbol Analysis Pass
 * ========================================================================= */

typedef enum {
    EV_SCOPE_MODULE = 0,
    EV_SCOPE_FUNC = 1,
    EV_SCOPE_CLASS = 2,
    EV_SCOPE_COMP = 3
} EvScopeKind;

typedef struct {
    const char *name;
    int from_free;  /* 0 = parent local/cell slot; 1 = parent free slot */
    int parent_idx;
} EvFreeSpec;

#define EV_STRMAP_THRESH 8

typedef struct {
    const char **keys;
    int *vals;
    int cap;
    int len;
} EvStrMap;

struct EvScope {
    EvScopeKind kind;
    EvScope *parent;
    const char *filename;
    const char *name;
    const char *qualname;

    const char **locals;
    uint8_t *is_cell;
    int nlocals;
    int cap_locals;
    EvStrMap locals_map;

    const char **globals;
    int nglobals;
    int cap_globals;
    EvStrMap globals_map;

    const char **nonlocals;
    int nnonlocals;
    int cap_nonlocals;
    EvStrMap nonlocals_map;

    EvFreeSpec *frees;
    int nfrees;
    int cap_frees;
    EvStrMap frees_map;

    const char **ref_names;
    int nref_names;
    int cap_ref_names;
    EvStrMap ref_names_map;

    int nparams_posonly;
    int nparams_pos;
    int nparams_kwonly;
    int has_varargs;
    int has_varkw;
    int needs_class_cell;
    int class_cell_slot;
    int is_gen;
    int is_async;
    int has_yield_from;
    int has_nonempty_return;
    uint8_t has_cells;
};

static inline uint64_t ev_cstr_hash(const char *s)
{
    uint64_t h = 1469598103934665603ULL;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        h = (h ^ (uint64_t)(*p++)) * 1099511628211ULL;
    }
    return h ^ (h >> 29);
}

static inline int ev_cstr_eq(const char *a, const char *b)
{
    return a == b || (a[0] == b[0] && strcmp(a, b) == 0);
}

static void ev_strmap_grow(EvStrMap *m, int min_cap)
{
    int ncap = m->cap ? m->cap * 2 : 32;
    while (ncap < min_cap) ncap *= 2;
    const char **nk = (const char **)rt_alloc_kind((size_t)ncap * sizeof(const char *), RT_GCK_PTRS);
    int *nv = (int *)rt_alloc_atomic((size_t)ncap * sizeof(int));
    uint64_t mask = (uint64_t)(ncap - 1);
    for (int i = 0; i < m->cap; i++) {
        const char *k = m->keys[i];
        if (!k) continue;
        uint64_t j = ev_cstr_hash(k) & mask;
        while (nk[j]) j = (j + 1) & mask;
        nk[j] = k;
        nv[j] = m->vals[i];
    }
    m->keys = nk;
    m->vals = nv;
    m->cap = ncap;
    rt_gc_wb(&m->keys);
    rt_gc_wb(&m->vals);
}

static int ev_strmap_find(const EvStrMap *m, const char *s)
{
    uint64_t mask = (uint64_t)(m->cap - 1);
    uint64_t j = ev_cstr_hash(s) & mask;
    for (;;) {
        const char *k = m->keys[j];
        if (!k) return -1;
        if (ev_cstr_eq(k, s)) return m->vals[j];
        j = (j + 1) & mask;
    }
}

static void ev_strmap_put(EvStrMap *m, const char *s, int val)
{
    if ((m->len + 1) * 2 > m->cap) ev_strmap_grow(m, (m->len + 1) * 2);
    uint64_t mask = (uint64_t)(m->cap - 1);
    uint64_t j = ev_cstr_hash(s) & mask;
    while (m->keys[j]) {
        if (ev_cstr_eq(m->keys[j], s)) {
            m->vals[j] = val;
            return;
        }
        j = (j + 1) & mask;
    }
    m->keys[j] = s;
    m->vals[j] = val;
    m->len++;
    rt_gc_wb(&m->keys[j]);
}

static void ev_strmap_build_from_cstrs(EvStrMap *m, const char *const *arr, int n)
{
    m->keys = NULL;
    m->vals = NULL;
    m->cap = 0;
    m->len = 0;
    if (n <= EV_STRMAP_THRESH) return;
    ev_strmap_grow(m, n * 2);
    for (int i = 0; i < n; i++) ev_strmap_put(m, arr[i], i);
}

static EvScope *ev_scope_new(EvScopeKind kind, EvScope *parent, const char *filename, const char *name, const char *qualname)
{
    EvScope *sc = (EvScope *)rt_alloc_kind(sizeof *sc, RT_GCK_IMMUTABLE);
    sc->kind = kind;
    sc->parent = parent;
    sc->filename = filename;
    sc->name = name;
    sc->qualname = qualname;
    sc->class_cell_slot = -1;
    return sc;
}

static int ev_strlist_find(const char *const *arr, int n, const char *s)
{
    for (int i = 0; i < n; i++) {
        if (ev_cstr_eq(arr[i], s)) return i;
    }
    return -1;
}

static int ev_strlist_find_mapped(const char *const *arr, int n, const EvStrMap *m, const char *s)
{
    if (m->cap > 0) return ev_strmap_find(m, s);
    return ev_strlist_find(arr, n, s);
}

static void ev_strlist_add_mapped(const char ***arr, int *len, int *cap, EvStrMap *m, const char *s)
{
    if (ev_strlist_find_mapped(*arr, *len, m, s) >= 0) return;
    if (*len == *cap) {
        int ncap = *cap ? *cap * 2 : 4;
        const char **na = (const char **)rt_alloc_kind((size_t)ncap * sizeof(const char *), RT_GCK_PTRS);
        if (*len > 0) memcpy(na, *arr, (size_t)(*len) * sizeof(const char *));
        *arr = na;
        *cap = ncap;
        rt_gc_wb(arr);
    }
    int idx = (*len)++;
    (*arr)[idx] = s;
    rt_gc_wb(&(*arr)[idx]);
    if (m->cap > 0) {
        ev_strmap_put(m, s, idx);
    } else if (*len > EV_STRMAP_THRESH) {
        ev_strmap_build_from_cstrs(m, *arr, *len);
    }
}

static inline int ev_scope_find_local(const EvScope *sc, const char *name)
{
    return ev_strlist_find_mapped(sc->locals, sc->nlocals, &sc->locals_map, name);
}

static inline int ev_scope_has_global(const EvScope *sc, const char *name)
{
    return sc->nglobals > 0 && ev_strlist_find_mapped(sc->globals, sc->nglobals, &sc->globals_map, name) >= 0;
}

static inline int ev_scope_has_nonlocal(const EvScope *sc, const char *name)
{
    return sc->nnonlocals > 0 && ev_strlist_find_mapped(sc->nonlocals, sc->nnonlocals, &sc->nonlocals_map, name) >= 0;
}

static inline void ev_scope_add_global(EvScope *sc, const char *name)
{
    ev_strlist_add_mapped(&sc->globals, &sc->nglobals, &sc->cap_globals, &sc->globals_map, name);
}

static inline void ev_scope_add_nonlocal(EvScope *sc, const char *name)
{
    ev_strlist_add_mapped(&sc->nonlocals, &sc->nnonlocals, &sc->cap_nonlocals, &sc->nonlocals_map, name);
}

static inline void ev_scope_add_ref_name(EvScope *sc, const char *name)
{
    ev_strlist_add_mapped(&sc->ref_names, &sc->nref_names, &sc->cap_ref_names, &sc->ref_names_map, name);
}

static int ev_scope_add_local(EvScope *sc, const char *name)
{
    int idx = ev_scope_find_local(sc, name);
    if (idx >= 0) return idx;
    if (sc->nlocals == sc->cap_locals) {
        int ncap = sc->cap_locals ? sc->cap_locals * 2 : 8;
        const char **nl = (const char **)rt_alloc_kind((size_t)ncap * sizeof(const char *), RT_GCK_PTRS);
        uint8_t *nc = (uint8_t *)rt_alloc_atomic((size_t)ncap);
        memset(nc, 0, (size_t)ncap);
        if (sc->nlocals > 0) {
            memcpy(nl, sc->locals, (size_t)sc->nlocals * sizeof(const char *));
            memcpy(nc, sc->is_cell, (size_t)sc->nlocals);
        }
        sc->locals = nl;
        sc->is_cell = nc;
        sc->cap_locals = ncap;
        rt_gc_wb(&sc->locals);
        rt_gc_wb(&sc->is_cell);
    }
    idx = sc->nlocals++;
    sc->locals[idx] = name;
    sc->is_cell[idx] = 0;
    rt_gc_wb(&sc->locals[idx]);
    if (sc->locals_map.cap > 0) {
        ev_strmap_put(&sc->locals_map, name, idx);
    } else if (sc->nlocals > EV_STRMAP_THRESH) {
        ev_strmap_build_from_cstrs(&sc->locals_map, sc->locals, sc->nlocals);
    }
    return idx;
}

static int ev_scope_find_free(EvScope *sc, const char *name)
{
    if (sc->frees_map.cap > 0) return ev_strmap_find(&sc->frees_map, name);
    for (int i = 0; i < sc->nfrees; i++) {
        if (ev_cstr_eq(sc->frees[i].name, name)) return i;
    }
    return -1;
}

static int ev_scope_add_free(EvScope *sc, const char *name, int from_free, int parent_idx)
{
    int idx = ev_scope_find_free(sc, name);
    if (idx >= 0) return idx;
    if (sc->nfrees == sc->cap_frees) {
        int ncap = sc->cap_frees ? sc->cap_frees * 2 : 4;
        EvFreeSpec *nf = (EvFreeSpec *)rt_alloc_kind((size_t)ncap * sizeof(EvFreeSpec), RT_GCK_IMMUTABLE);
        if (sc->nfrees > 0) memcpy(nf, sc->frees, (size_t)sc->nfrees * sizeof(EvFreeSpec));
        sc->frees = nf;
        sc->cap_frees = ncap;
        rt_gc_wb(&sc->frees);
    }
    idx = sc->nfrees++;
    sc->frees[idx].name = name;
    sc->frees[idx].from_free = from_free;
    sc->frees[idx].parent_idx = parent_idx;
    rt_gc_wb(&sc->frees[idx].name);
    if (sc->frees_map.cap > 0) {
        ev_strmap_put(&sc->frees_map, name, idx);
    } else if (sc->nfrees > EV_STRMAP_THRESH) {
        ev_strmap_grow(&sc->frees_map, sc->nfrees * 2);
        for (int i = 0; i < sc->nfrees; i++) ev_strmap_put(&sc->frees_map, sc->frees[i].name, i);
    }
    return idx;
}

/* Recursively try to capture `name` from an enclosing function scope (skipping class scopes,
 * except for the special `__class__` cell which lives on the class scope). */
static int ev_scope_capture(EvScope *sc, const char *name)
{
    int existing = ev_scope_find_free(sc, name);
    if (existing >= 0) return existing;

    EvScope *p = sc->parent;
    if (!p) return -1;

    if (p->kind == EV_SCOPE_CLASS) {
        if (name[0] == '_' && strcmp(name, "__class__") == 0) {
            if (!p->needs_class_cell) {
                p->needs_class_cell = 1;
                p->class_cell_slot = ev_scope_add_local(p, "__class__");
                p->is_cell[p->class_cell_slot] = 1;
                p->has_cells = 1;
            }
            return ev_scope_add_free(sc, "__class__", 0, p->class_cell_slot);
        }
        /* Class body locals are invisible to nested methods; thread through parent of class */
        int pfree = ev_scope_capture(p, name);
        if (pfree >= 0) {
            return ev_scope_add_free(sc, name, 1, pfree);
        }
        return -1;
    }

    if (p->kind == EV_SCOPE_FUNC || p->kind == EV_SCOPE_COMP) {
        int lidx = ev_scope_find_local(p, name);
        if (lidx >= 0) {
            p->is_cell[lidx] = 1;
            p->has_cells = 1;
            return ev_scope_add_free(sc, name, 0, lidx);
        }
        if (ev_scope_has_global(p, name)) {
            return -1;
        }
        int pfree = ev_scope_capture(p, name);
        if (pfree >= 0) {
            return ev_scope_add_free(sc, name, 1, pfree);
        }
    }
    return -1;
}

static void ev_collect_target_binds(EvScope *sc, EvNode *t)
{
    if (!t) return;
    switch (t->kind) {
    case EV_N_NAME:
        if (sc->kind == EV_SCOPE_FUNC || sc->kind == EV_SCOPE_COMP) ev_scope_add_local(sc, t->u.name.id);
        break;
    case EV_N_TUPLE:
    case EV_N_LIST:
        for (int i = 0; i < t->u.seq.len; i++) ev_collect_target_binds(sc, t->u.seq.items[i]);
        break;
    case EV_N_STARRED:
        ev_collect_target_binds(sc, t->u.op.a);
        break;
    default:
        break;
    }
}

/* Collect walrus := bindings inside comprehensions into the nearest non-comp enclosing scope (PEP 572) */
static void ev_check_no_walrus_in_expr(EvScope *sc, EvNode *n)
{
    if (!n) return;
    if (n->kind == EV_N_WALRUS) {
        ev_syntax_err(sc->filename, n->line, "assignment expression cannot be used in a comprehension iterable expression");
    }
    switch (n->kind) {
    case EV_N_UNARY: case EV_N_STARRED: ev_check_no_walrus_in_expr(sc, n->u.op.a); break;
    case EV_N_BINOP: case EV_N_BOOLOP:
        ev_check_no_walrus_in_expr(sc, n->u.op.a);
        ev_check_no_walrus_in_expr(sc, n->u.op.b);
        break;
    case EV_N_COMPARE:
        ev_check_no_walrus_in_expr(sc, n->u.cmp.left);
        for (int i = 0; i < n->u.cmp.len; i++) ev_check_no_walrus_in_expr(sc, n->u.cmp.comparators[i]);
        break;
    case EV_N_IFEXP:
        ev_check_no_walrus_in_expr(sc, n->u.ifexp.cond);
        ev_check_no_walrus_in_expr(sc, n->u.ifexp.body);
        ev_check_no_walrus_in_expr(sc, n->u.ifexp.orelse);
        break;
    case EV_N_LIST: case EV_N_TUPLE: case EV_N_SET:
        for (int i = 0; i < n->u.seq.len; i++) ev_check_no_walrus_in_expr(sc, n->u.seq.items[i]);
        break;
    case EV_N_DICT:
        for (int i = 0; i < n->u.dict.len; i++) {
            ev_check_no_walrus_in_expr(sc, n->u.dict.entries[i].key);
            ev_check_no_walrus_in_expr(sc, n->u.dict.entries[i].val);
        }
        break;
    case EV_N_ATTR: ev_check_no_walrus_in_expr(sc, n->u.attr.obj); break;
    case EV_N_SUBSCRIPT:
        ev_check_no_walrus_in_expr(sc, n->u.sub.obj);
        ev_check_no_walrus_in_expr(sc, n->u.sub.idx);
        break;
    case EV_N_SLICE:
        ev_check_no_walrus_in_expr(sc, n->u.slice.lower);
        ev_check_no_walrus_in_expr(sc, n->u.slice.upper);
        ev_check_no_walrus_in_expr(sc, n->u.slice.step);
        break;
    case EV_N_CALL:
        ev_check_no_walrus_in_expr(sc, n->u.call.callee);
        for (int i = 0; i < n->u.call.nargs; i++) ev_check_no_walrus_in_expr(sc, n->u.call.args[i].val);
        break;
    case EV_N_JOINED_STR:
        for (int i = 0; i < n->u.fstr.len; i++) {
            if (n->u.fstr.parts[i].is_expr) {
                ev_check_no_walrus_in_expr(sc, n->u.fstr.parts[i].expr);
                ev_check_no_walrus_in_expr(sc, n->u.fstr.parts[i].spec);
            }
        }
        break;
    default: break;
    }
}

static void ev_collect_pat_binds(EvScope *sc, EvPattern *pat)
{
    if (!pat) return;
    switch (pat->kind) {
    case EV_PAT_CAPTURE:
        ev_collect_target_binds(sc, pat->u.name_node);
        break;
    case EV_PAT_AS:
        ev_collect_pat_binds(sc, pat->u.asp.inner);
        ev_collect_target_binds(sc, pat->u.asp.name_node);
        break;
    case EV_PAT_OR:
        for (int i = 0; i < pat->u.orp.nalts; i++) ev_collect_pat_binds(sc, pat->u.orp.alts[i]);
        break;
    case EV_PAT_SEQ:
        for (int i = 0; i < pat->u.seq.nitems; i++) ev_collect_pat_binds(sc, pat->u.seq.items[i]);
        if (pat->u.seq.star_name) ev_collect_target_binds(sc, pat->u.seq.star_name);
        break;
    case EV_PAT_MAPPING:
        for (int i = 0; i < pat->u.map.npairs; i++) ev_collect_pat_binds(sc, pat->u.map.vals[i]);
        if (pat->u.map.rest_name) ev_collect_target_binds(sc, pat->u.map.rest_name);
        break;
    case EV_PAT_CLASS:
        for (int i = 0; i < pat->u.cls.npos; i++) ev_collect_pat_binds(sc, pat->u.cls.pos[i]);
        for (int i = 0; i < pat->u.cls.nkw; i++) ev_collect_pat_binds(sc, pat->u.cls.kw_pats[i]);
        break;
    default:
        break;
    }
}

static void ev_scope_collect_walrus_only(EvScope *target_sc, EvNode *n)
{
    if (!n) return;
    switch (n->kind) {
    case EV_N_WALRUS:
        if (target_sc->kind == EV_SCOPE_CLASS) {
            ev_syntax_err(target_sc->filename, n->line, "assignment expression within a comprehension cannot be used in a class body");
        }
        if (target_sc->kind == EV_SCOPE_FUNC) {
            ev_scope_add_local(target_sc, n->u.walrus.target->u.name.id);
        }
        ev_scope_collect_walrus_only(target_sc, n->u.walrus.val);
        break;
    case EV_N_UNARY: case EV_N_STARRED:
        ev_scope_collect_walrus_only(target_sc, n->u.op.a);
        break;
    case EV_N_BINOP: case EV_N_BOOLOP:
        ev_scope_collect_walrus_only(target_sc, n->u.op.a);
        ev_scope_collect_walrus_only(target_sc, n->u.op.b);
        break;
    case EV_N_COMPARE:
        ev_scope_collect_walrus_only(target_sc, n->u.cmp.left);
        for (int i = 0; i < n->u.cmp.len; i++) ev_scope_collect_walrus_only(target_sc, n->u.cmp.comparators[i]);
        break;
    case EV_N_IFEXP:
        ev_scope_collect_walrus_only(target_sc, n->u.ifexp.cond);
        ev_scope_collect_walrus_only(target_sc, n->u.ifexp.body);
        ev_scope_collect_walrus_only(target_sc, n->u.ifexp.orelse);
        break;
    case EV_N_LIST: case EV_N_TUPLE: case EV_N_SET:
        for (int i = 0; i < n->u.seq.len; i++) ev_scope_collect_walrus_only(target_sc, n->u.seq.items[i]);
        break;
    case EV_N_DICT:
        for (int i = 0; i < n->u.dict.len; i++) {
            ev_scope_collect_walrus_only(target_sc, n->u.dict.entries[i].key);
            ev_scope_collect_walrus_only(target_sc, n->u.dict.entries[i].val);
        }
        break;
    case EV_N_ATTR: ev_scope_collect_walrus_only(target_sc, n->u.attr.obj); break;
    case EV_N_SUBSCRIPT:
        ev_scope_collect_walrus_only(target_sc, n->u.sub.obj);
        ev_scope_collect_walrus_only(target_sc, n->u.sub.idx);
        break;
    case EV_N_SLICE:
        ev_scope_collect_walrus_only(target_sc, n->u.slice.lower);
        ev_scope_collect_walrus_only(target_sc, n->u.slice.upper);
        ev_scope_collect_walrus_only(target_sc, n->u.slice.step);
        break;
    case EV_N_CALL:
        ev_scope_collect_walrus_only(target_sc, n->u.call.callee);
        for (int i = 0; i < n->u.call.nargs; i++) ev_scope_collect_walrus_only(target_sc, n->u.call.args[i].val);
        break;
    case EV_N_JOINED_STR:
        for (int i = 0; i < n->u.fstr.len; i++) {
            if (n->u.fstr.parts[i].is_expr) {
                ev_scope_collect_walrus_only(target_sc, n->u.fstr.parts[i].expr);
                ev_scope_collect_walrus_only(target_sc, n->u.fstr.parts[i].spec);
            }
        }
        break;
    case EV_N_LISTCOMP: case EV_N_SETCOMP: case EV_N_DICTCOMP: case EV_N_GENEXP:
        ev_scope_collect_walrus_only(target_sc, n->u.comp.elt);
        ev_scope_collect_walrus_only(target_sc, n->u.comp.val);
        for (int i = 0; i < n->u.comp.nclauses; i++) {
            ev_scope_collect_walrus_only(target_sc, n->u.comp.clauses[i].iter);
            for (int j = 0; j < n->u.comp.clauses[i].nifs; j++) {
                ev_scope_collect_walrus_only(target_sc, n->u.comp.clauses[i].ifs[j]);
            }
        }
        break;
    default:
        break;
    }
}

/* Pass 1: collect global/nonlocal declarations and local bindings in this scope (without descending into child defs/classes) */
static void ev_scope_collect(EvScope *sc, EvNode *n)
{
    if (!n) return;
    switch (n->kind) {
    case EV_N_SUITE:
        for (int i = 0; i < n->u.seq.len; i++) ev_scope_collect(sc, n->u.seq.items[i]);
        break;
    case EV_N_EXPR_STMT:
        ev_scope_collect(sc, n->u.op.a);
        break;
    case EV_N_RETURN:
        if (n->u.op.a) sc->has_nonempty_return = 1;
        ev_scope_collect(sc, n->u.op.a);
        break;
    case EV_N_YIELD:
        sc->is_gen = 1;
        ev_scope_collect(sc, n->u.op.a);
        break;
    case EV_N_YIELD_FROM:
        sc->is_gen = 1;
        sc->has_yield_from = 1;
        ev_scope_collect(sc, n->u.op.a);
        break;
    case EV_N_AWAIT:
        ev_scope_collect(sc, n->u.op.a);
        break;
    case EV_N_RAISE:
    case EV_N_ASSERT:
        ev_scope_collect(sc, n->u.op.a);
        ev_scope_collect(sc, n->u.op.b);
        break;
    case EV_N_ASSIGN:
        for (int i = 0; i < n->u.assign.ntargets; i++) ev_collect_target_binds(sc, n->u.assign.targets[i]);
        ev_scope_collect(sc, n->u.assign.val);
        break;
    case EV_N_AUGASSIGN:
        ev_collect_target_binds(sc, n->u.aug.target);
        ev_scope_collect(sc, n->u.aug.val);
        break;
    case EV_N_ANNASSIGN:
        if (n->u.ann.target->kind == EV_N_NAME) ev_collect_target_binds(sc, n->u.ann.target);
        ev_scope_collect(sc, n->u.ann.val);
        break;
    case EV_N_DEL:
        for (int i = 0; i < n->u.seq.len; i++) ev_collect_target_binds(sc, n->u.seq.items[i]);
        break;
    case EV_N_GLOBAL:
        for (int i = 0; i < n->u.names.len; i++) {
            ev_scope_add_global(sc, n->u.names.names[i]);
        }
        break;
    case EV_N_NONLOCAL:
        if (sc->kind == EV_SCOPE_MODULE) {
            ev_syntax_err(sc->filename, n->line, "nonlocal declaration not allowed at module level");
        }
        for (int i = 0; i < n->u.names.len; i++) {
            ev_scope_add_nonlocal(sc, n->u.names.names[i]);
        }
        break;
    case EV_N_IF:
    case EV_N_WHILE:
        ev_scope_collect(sc, n->u.ifstmt.test);
        ev_scope_collect(sc, n->u.ifstmt.body);
        ev_scope_collect(sc, n->u.ifstmt.orelse);
        break;
    case EV_N_FOR:
    case EV_N_ASYNC_FOR:
        ev_collect_target_binds(sc, n->u.forstmt.target);
        ev_scope_collect(sc, n->u.forstmt.iter);
        ev_scope_collect(sc, n->u.forstmt.body);
        ev_scope_collect(sc, n->u.forstmt.orelse);
        break;
    case EV_N_TRY:
        ev_scope_collect(sc, n->u.trystmt.body);
        for (int i = 0; i < n->u.trystmt.nhandlers; i++) {
            ev_scope_collect(sc, n->u.trystmt.handlers[i].type);
            if (n->u.trystmt.handlers[i].name_node) {
                ev_collect_target_binds(sc, n->u.trystmt.handlers[i].name_node);
            }
            ev_scope_collect(sc, n->u.trystmt.handlers[i].body);
        }
        ev_scope_collect(sc, n->u.trystmt.orelse);
        ev_scope_collect(sc, n->u.trystmt.finalbody);
        break;
    case EV_N_WITH:
    case EV_N_ASYNC_WITH:
        for (int i = 0; i < n->u.withstmt.nitems; i++) {
            ev_scope_collect(sc, n->u.withstmt.items[i].ctx);
            ev_collect_target_binds(sc, n->u.withstmt.items[i].target);
        }
        ev_scope_collect(sc, n->u.withstmt.body);
        break;
    case EV_N_FUNCDEF:
        if (sc->kind == EV_SCOPE_FUNC) ev_scope_add_local(sc, n->u.func.name);
        for (int i = 0; i < n->u.func.ndecos; i++) ev_scope_collect(sc, n->u.func.decos[i]);
        for (int i = 0; i < n->u.func.params.len; i++) ev_scope_collect(sc, n->u.func.params.items[i].dflt);
        break;
    case EV_N_CLASSDEF:
        if (sc->kind == EV_SCOPE_FUNC) ev_scope_add_local(sc, n->u.cls.name);
        for (int i = 0; i < n->u.cls.ndecos; i++) ev_scope_collect(sc, n->u.cls.decos[i]);
        for (int i = 0; i < n->u.cls.nargs; i++) ev_scope_collect(sc, n->u.cls.args[i].val);
        break;
    case EV_N_IMPORT:
    case EV_N_IMPORT_FROM:
        for (int i = 0; i < n->u.imp.naliases; i++) {
            ev_collect_target_binds(sc, n->u.imp.aliases[i].bind_node);
        }
        break;
    case EV_N_WALRUS:
        if (sc->kind != EV_SCOPE_COMP) ev_collect_target_binds(sc, n->u.walrus.target);
        ev_scope_collect(sc, n->u.walrus.val);
        break;
    case EV_N_UNARY:
    case EV_N_STARRED:
        ev_scope_collect(sc, n->u.op.a);
        break;
    case EV_N_BINOP:
    case EV_N_BOOLOP:
        ev_scope_collect(sc, n->u.op.a);
        ev_scope_collect(sc, n->u.op.b);
        break;
    case EV_N_COMPARE:
        ev_scope_collect(sc, n->u.cmp.left);
        for (int i = 0; i < n->u.cmp.len; i++) ev_scope_collect(sc, n->u.cmp.comparators[i]);
        break;
    case EV_N_IFEXP:
        ev_scope_collect(sc, n->u.ifexp.cond);
        ev_scope_collect(sc, n->u.ifexp.body);
        ev_scope_collect(sc, n->u.ifexp.orelse);
        break;
    case EV_N_LIST:
    case EV_N_TUPLE:
    case EV_N_SET:
        for (int i = 0; i < n->u.seq.len; i++) ev_scope_collect(sc, n->u.seq.items[i]);
        break;
    case EV_N_DICT:
        for (int i = 0; i < n->u.dict.len; i++) {
            ev_scope_collect(sc, n->u.dict.entries[i].key);
            ev_scope_collect(sc, n->u.dict.entries[i].val);
        }
        break;
    case EV_N_ATTR:
        ev_scope_collect(sc, n->u.attr.obj);
        break;
    case EV_N_SUBSCRIPT:
        ev_scope_collect(sc, n->u.sub.obj);
        ev_scope_collect(sc, n->u.sub.idx);
        break;
    case EV_N_SLICE:
        ev_scope_collect(sc, n->u.slice.lower);
        ev_scope_collect(sc, n->u.slice.upper);
        ev_scope_collect(sc, n->u.slice.step);
        break;
    case EV_N_CALL:
        ev_scope_collect(sc, n->u.call.callee);
        for (int i = 0; i < n->u.call.nargs; i++) ev_scope_collect(sc, n->u.call.args[i].val);
        break;
    case EV_N_LAMBDA:
        for (int i = 0; i < n->u.func.params.len; i++) ev_scope_collect(sc, n->u.func.params.items[i].dflt);
        break;
    case EV_N_JOINED_STR:
        for (int i = 0; i < n->u.fstr.len; i++) {
            if (n->u.fstr.parts[i].is_expr) {
                ev_scope_collect(sc, n->u.fstr.parts[i].expr);
                ev_scope_collect(sc, n->u.fstr.parts[i].spec);
            }
        }
        break;
    case EV_N_LISTCOMP:
    case EV_N_SETCOMP:
    case EV_N_DICTCOMP:
    case EV_N_GENEXP: {
        ev_check_no_walrus_in_expr(sc, n->u.comp.clauses[0].iter);
        ev_scope_collect(sc, n->u.comp.clauses[0].iter);
        EvScope *non_comp = sc;
        while (non_comp && non_comp->kind == EV_SCOPE_COMP) non_comp = non_comp->parent;
        if (non_comp) {
            ev_scope_collect_walrus_only(non_comp, n->u.comp.elt);
            ev_scope_collect_walrus_only(non_comp, n->u.comp.val);
            for (int i = 0; i < n->u.comp.nclauses; i++) {
                if (i > 0) ev_scope_collect_walrus_only(non_comp, n->u.comp.clauses[i].iter);
                for (int j = 0; j < n->u.comp.clauses[i].nifs; j++) {
                    ev_scope_collect_walrus_only(non_comp, n->u.comp.clauses[i].ifs[j]);
                }
            }
        }
        break;
    }
    case EV_N_MATCH:
        ev_scope_collect(sc, n->u.matchstmt.subject);
        for (int i = 0; i < n->u.matchstmt.ncases; i++) {
            ev_collect_pat_binds(sc, n->u.matchstmt.cases[i].pat);
            ev_scope_collect(sc, n->u.matchstmt.cases[i].guard);
            ev_scope_collect(sc, n->u.matchstmt.cases[i].body);
        }
        break;
    default:
        break;
    }
}

static void ev_scope_finalize_locals(EvScope *sc, int nparams, int line)
{
    /* Validate global / nonlocal conflicts and remove global/nonlocal from locals[] */
    for (int i = 0; i < sc->nnonlocals; i++) {
        const char *nm = sc->nonlocals[i];
        if (ev_scope_has_global(sc, nm)) {
            ev_syntax_err(sc->filename, line, "name is nonlocal and global");
        }
        int lidx = ev_scope_find_local(sc, nm);
        if (lidx >= 0 && lidx < nparams) {
            ev_syntax_err(sc->filename, line, "name is parameter and nonlocal");
        }
    }
    for (int i = 0; i < sc->nglobals; i++) {
        const char *nm = sc->globals[i];
        int lidx = ev_scope_find_local(sc, nm);
        if (lidx >= 0 && lidx < nparams) {
            ev_syntax_err(sc->filename, line, "name is parameter and global");
        }
    }
    if (sc->kind == EV_SCOPE_FUNC && sc->nlocals > 0 && (sc->nglobals > 0 || sc->nnonlocals > 0)) {
        int dst = 0;
        for (int i = 0; i < sc->nlocals; i++) {
            const char *nm = sc->locals[i];
            if (ev_scope_has_global(sc, nm) || ev_scope_has_nonlocal(sc, nm)) {
                continue;
            }
            sc->locals[dst] = sc->locals[i];
            sc->is_cell[dst] = sc->is_cell[i];
            dst++;
        }
        if (dst != sc->nlocals) {
            sc->nlocals = dst;
            ev_strmap_build_from_cstrs(&sc->locals_map, sc->locals, sc->nlocals);
        }
    }
    /* Resolve all nonlocal declarations immediately against enclosing scopes */
    for (int i = 0; i < sc->nnonlocals; i++) {
        const char *nm = sc->nonlocals[i];
        if (ev_scope_capture(sc, nm) < 0) {
            ev_syntax_err(sc->filename, line, "no binding for nonlocal found");
        }
    }
}

static void ev_resolve_name(EvScope *sc, EvNode *n)
{
    const char *id = n->u.name.id;
    if (sc->kind == EV_SCOPE_MODULE) {
        if (ev_scope_has_global(sc, id)) {
            n->u.name.var_kind = EV_VAR_GLOBAL;
        } else {
            n->u.name.var_kind = EV_VAR_CLASS_NAME; /* module scope: locals/globals lookup */
        }
        n->u.name.nm = rt_name_c(id);
        ev_scope_add_ref_name(sc, id);
        return;
    }
    if (ev_scope_has_global(sc, id)) {
        n->u.name.var_kind = EV_VAR_GLOBAL;
        n->u.name.nm = rt_name_c(id);
        ev_scope_add_ref_name(sc, id);
        return;
    }
    if (sc->kind == EV_SCOPE_CLASS) {
        if (ev_scope_has_nonlocal(sc, id)) {
            int fidx = ev_scope_find_free(sc, id);
            n->u.name.var_kind = EV_VAR_FREE;
            n->u.name.slot = fidx;
            return;
        }
        /* Class body name: check class ns first, else freevar (if captured), else global/builtin */
        int fidx = ev_scope_capture(sc, id);
        n->u.name.var_kind = EV_VAR_CLASS_NAME;
        n->u.name.slot = fidx; /* >= 0 if fallback freevar exists */
        n->u.name.nm = rt_name_c(id);
        ev_scope_add_ref_name(sc, id);
        return;
    }
    /* EV_SCOPE_FUNC or EV_SCOPE_COMP */
    int lidx = ev_scope_find_local(sc, id);
    if (lidx >= 0) {
        n->u.name.var_kind = EV_VAR_LOCAL; /* upgraded to EV_VAR_CELL after children run if is_cell[lidx] */
        n->u.name.slot = lidx;
        return;
    }
    int fidx = ev_scope_capture(sc, id);
    if (fidx >= 0) {
        n->u.name.var_kind = EV_VAR_FREE;
        n->u.name.slot = fidx;
        return;
    }
    if (sc->kind == EV_SCOPE_COMP) {
        /* If enclosing non-comp scope is MODULE, allow locals/globals lookup (PEP 709) */
        EvScope *anc = sc->parent;
        while (anc && anc->kind == EV_SCOPE_COMP) anc = anc->parent;
        if (anc && anc->kind == EV_SCOPE_MODULE) {
            n->u.name.var_kind = EV_VAR_CLASS_NAME;
            n->u.name.slot = -1;
            n->u.name.nm = rt_name_c(id);
            ev_scope_add_ref_name(sc, id);
            return;
        }
    }
    n->u.name.var_kind = EV_VAR_GLOBAL;
    n->u.name.nm = rt_name_c(id);
    ev_scope_add_ref_name(sc, id);
}

static char *ev_make_qualname(EvScope *parent, const char *child)
{
    if (!parent || parent->kind == EV_SCOPE_MODULE) return ev_strdup(child);
    const char *sep = (parent->kind == EV_SCOPE_FUNC) ? ".<locals>." : ".";
    size_t n = strlen(parent->qualname) + strlen(sep) + strlen(child);
    char *s = (char *)rt_alloc_atomic(n + 1);
    snprintf(s, n + 1, "%s%s%s", parent->qualname, sep, child);
    return s;
}

static void ev_scope_resolve(EvScope *sc, EvNode *n, int in_loop);
static void ev_scope_upgrade_cells(EvScope *sc, EvNode *n);
static EvBC *ev_bc_compile_func(EvNode *fn);

static int ev_node_has_await(EvNode *n)
{
    if (!n) return 0;
    switch (n->kind) {
    case EV_N_AWAIT:
    case EV_N_ASYNC_FOR:
    case EV_N_ASYNC_WITH:
        return 1;
    case EV_N_FUNCDEF:
    case EV_N_LAMBDA:
    case EV_N_CLASSDEF:
    case EV_N_GENEXP:
        return 0;
    case EV_N_UNARY: case EV_N_STARRED: case EV_N_EXPR_STMT: case EV_N_RETURN:
    case EV_N_YIELD: case EV_N_YIELD_FROM:
        return ev_node_has_await(n->u.op.a);
    case EV_N_BINOP: case EV_N_BOOLOP: case EV_N_RAISE: case EV_N_ASSERT:
        return ev_node_has_await(n->u.op.a) || ev_node_has_await(n->u.op.b);
    case EV_N_COMPARE:
        if (ev_node_has_await(n->u.cmp.left)) return 1;
        for (int i = 0; i < n->u.cmp.len; i++) if (ev_node_has_await(n->u.cmp.comparators[i])) return 1;
        return 0;
    case EV_N_IFEXP:
        return ev_node_has_await(n->u.ifexp.cond) || ev_node_has_await(n->u.ifexp.body) || ev_node_has_await(n->u.ifexp.orelse);
    case EV_N_WALRUS:
        return ev_node_has_await(n->u.walrus.val);
    case EV_N_ATTR:
        return ev_node_has_await(n->u.attr.obj);
    case EV_N_SUBSCRIPT:
        return ev_node_has_await(n->u.sub.obj) || ev_node_has_await(n->u.sub.idx);
    case EV_N_SLICE:
        return ev_node_has_await(n->u.slice.lower) || ev_node_has_await(n->u.slice.upper) || ev_node_has_await(n->u.slice.step);
    case EV_N_CALL:
        if (ev_node_has_await(n->u.call.callee)) return 1;
        for (int i = 0; i < n->u.call.nargs; i++) if (ev_node_has_await(n->u.call.args[i].val)) return 1;
        return 0;
    case EV_N_LIST: case EV_N_TUPLE: case EV_N_SET: case EV_N_SUITE: case EV_N_DEL:
        for (int i = 0; i < n->u.seq.len; i++) if (ev_node_has_await(n->u.seq.items[i])) return 1;
        return 0;
    case EV_N_DICT:
        for (int i = 0; i < n->u.dict.len; i++) {
            if (ev_node_has_await(n->u.dict.entries[i].key) || ev_node_has_await(n->u.dict.entries[i].val)) return 1;
        }
        return 0;
    case EV_N_JOINED_STR:
        for (int i = 0; i < n->u.fstr.len; i++) {
            if (n->u.fstr.parts[i].is_expr &&
                (ev_node_has_await(n->u.fstr.parts[i].expr) || ev_node_has_await(n->u.fstr.parts[i].spec))) return 1;
        }
        return 0;
    case EV_N_LISTCOMP: case EV_N_SETCOMP: case EV_N_DICTCOMP:
        if (n->u.comp.is_async || ev_node_has_await(n->u.comp.elt) || ev_node_has_await(n->u.comp.val)) return 1;
        for (int i = 0; i < n->u.comp.nclauses; i++) {
            if (ev_node_has_await(n->u.comp.clauses[i].iter)) return 1;
            for (int j = 0; j < n->u.comp.clauses[i].nifs; j++) if (ev_node_has_await(n->u.comp.clauses[i].ifs[j])) return 1;
        }
        return 0;
    default:
        return 0;
    }
}

static void ev_analyze_func_scope(EvScope *parent, EvNode *fn)
{
    const char *qn = ev_make_qualname(parent, fn->u.func.name);
    EvScope *child = ev_scope_new(EV_SCOPE_FUNC, parent, parent->filename, fn->u.func.name, qn);
    EvParams *ps = &fn->u.func.params;
    child->nparams_posonly = ps->nposonly;
    child->nparams_pos = ps->npos;
    child->nparams_kwonly = ps->nkwonly;
    child->has_varargs = (ps->varargs_idx >= 0);
    child->has_varkw = (ps->varkw_idx >= 0);
    child->is_async = fn->u.func.is_async;

    /* Add parameters in canonical bind_sig slot order:
     * positional (posonly + regular), kwonly, *args, **kwargs */
    for (int i = 0; i < ps->len; i++) {
        if (ps->items[i].kind == 0 || ps->items[i].kind == 1) ev_scope_add_local(child, ps->items[i].name);
    }
    for (int i = 0; i < ps->len; i++) {
        if (ps->items[i].kind == 3) ev_scope_add_local(child, ps->items[i].name);
    }
    if (ps->varargs_idx >= 0) ev_scope_add_local(child, ps->items[ps->varargs_idx].name);
    if (ps->varkw_idx >= 0) ev_scope_add_local(child, ps->items[ps->varkw_idx].name);
    int nparams_total = child->nlocals;

    ev_scope_collect(child, fn->u.func.body);
    if (child->is_async && child->has_yield_from) {
        ev_syntax_err(child->filename, fn->line, "'yield from' inside async function");
    }
    if (child->is_async && child->is_gen && child->has_nonempty_return) {
        ev_syntax_err(child->filename, fn->line, "'return' with value in async generator");
    }
    ev_scope_finalize_locals(child, nparams_total, fn->line);
    ev_scope_resolve(child, fn->u.func.body, 0);
    if (child->has_cells) ev_scope_upgrade_cells(child, fn->u.func.body);
    fn->u.func.scope = child;
    if (child->is_gen || child->is_async) {
        fn->u.func.bc = ev_bc_compile_func(fn);
    }
}

static void ev_analyze_class_scope(EvScope *parent, EvNode *cn)
{
    const char *qn = ev_make_qualname(parent, cn->u.cls.name);
    EvScope *child = ev_scope_new(EV_SCOPE_CLASS, parent, parent->filename, cn->u.cls.name, qn);
    ev_scope_collect(child, cn->u.cls.body);
    ev_scope_finalize_locals(child, 0, cn->line);
    ev_scope_resolve(child, cn->u.cls.body, 0);
    cn->u.cls.scope = child;
}

static void ev_analyze_comp_scope(EvScope *parent, EvNode *cn)
{
    const char *cname = (cn->kind == EV_N_LISTCOMP) ? "<listcomp>"
                      : (cn->kind == EV_N_SETCOMP) ? "<setcomp>"
                      : (cn->kind == EV_N_DICTCOMP) ? "<dictcomp>" : "<genexpr>";
    const char *qn = ev_make_qualname(parent, cname);
    EvScope *child = ev_scope_new(EV_SCOPE_COMP, parent, parent->filename, cname, qn);

    /* Outermost iterable is evaluated in parent scope */
    ev_scope_resolve(parent, cn->u.comp.clauses[0].iter, 0);

    if (cn->kind == EV_N_GENEXP) {
        /* Desugar generator expression into a compiled generator/async-generator function
         * taking the eagerly evaluated outer iterator as parameter '.0'. */
        int is_agen = cn->u.comp.is_async || ev_node_has_await(cn->u.comp.elt);
        for (int i = 0; !is_agen && i < cn->u.comp.nclauses; i++) {
            if (i > 0 && ev_node_has_await(cn->u.comp.clauses[i].iter)) is_agen = 1;
            for (int j = 0; !is_agen && j < cn->u.comp.clauses[i].nifs; j++) {
                if (ev_node_has_await(cn->u.comp.clauses[i].ifs[j])) is_agen = 1;
            }
        }
        EvNode *yn = ev_node(EV_N_YIELD, cn->line);
        yn->u.op.a = cn->u.comp.elt;
        EvNode *inner = ev_node(EV_N_EXPR_STMT, cn->line);
        inner->u.op.a = yn;
        for (int i = cn->u.comp.nclauses - 1; i >= 0; i--) {
            EvCompClause *cl = &cn->u.comp.clauses[i];
            EvNode *body = inner;
            for (int j = cl->nifs - 1; j >= 0; j--) {
                EvNode *ifn = ev_node(EV_N_IF, cl->ifs[j]->line);
                ifn->u.ifstmt.test = cl->ifs[j];
                ifn->u.ifstmt.body = body;
                body = ifn;
            }
            EvNode *fn = ev_node(cl->is_async ? EV_N_ASYNC_FOR : EV_N_FOR, cn->line);
            fn->u.forstmt.target = cl->target;
            fn->u.forstmt.iter = (i == 0) ? ev_name_node(".0", cn->line) : cl->iter;
            fn->u.forstmt.body = body;
            inner = fn;
        }
        EvNode *su = ev_node(EV_N_SUITE, cn->line);
        EvNode **one = (EvNode **)rt_alloc(sizeof(EvNode *));
        one[0] = inner;
        su->u.seq.items = one;
        su->u.seq.len = 1;

        EvNode *gfn = ev_node(EV_N_FUNCDEF, cn->line);
        gfn->u.func.name = "<genexpr>";
        gfn->u.func.body = su;
        gfn->u.func.is_async = is_agen;

        child->is_gen = 1;
        child->is_async = is_agen;
        ev_scope_add_local(child, ".0");
        for (int i = 0; i < cn->u.comp.nclauses; i++) {
            ev_collect_target_binds(child, cn->u.comp.clauses[i].target);
        }
        ev_scope_resolve(child, su, 0);
        if (child->has_cells) ev_scope_upgrade_cells(child, su);
        gfn->u.func.scope = child;
        gfn->u.func.bc = ev_bc_compile_func(gfn);
        cn->u.comp.scope = child;
        cn->u.comp.gen_fn = gfn;
        return;
    }

    /* Non-genexp comprehension: inherit async flag from enclosing function for `await`/`async for` checks */
    EvScope *encl = parent;
    while (encl && encl->kind == EV_SCOPE_COMP) encl = encl->parent;
    if (encl) child->is_async = encl->is_async;
    if (cn->u.comp.is_async && !child->is_async) {
        ev_syntax_err(parent->filename, cn->line, "'async for' outside async function");
    }

    /* Collect iteration target locals for all clauses */
    for (int i = 0; i < cn->u.comp.nclauses; i++) {
        ev_collect_target_binds(child, cn->u.comp.clauses[i].target);
    }
    /* Resolve inner clauses and elt/val inside child comp scope */
    for (int i = 0; i < cn->u.comp.nclauses; i++) {
        ev_scope_resolve(child, cn->u.comp.clauses[i].target, 0);
        if (i > 0) ev_scope_resolve(child, cn->u.comp.clauses[i].iter, 0);
        for (int j = 0; j < cn->u.comp.clauses[i].nifs; j++) {
            ev_scope_resolve(child, cn->u.comp.clauses[i].ifs[j], 0);
        }
    }
    ev_scope_resolve(child, cn->u.comp.elt, 0);
    ev_scope_resolve(child, cn->u.comp.val, 0);

    /* Upgrade any captured comprehension locals to cells */
    if (child->has_cells) {
        for (int i = 0; i < cn->u.comp.nclauses; i++) {
            ev_scope_upgrade_cells(child, cn->u.comp.clauses[i].target);
            if (i > 0) ev_scope_upgrade_cells(child, cn->u.comp.clauses[i].iter);
            for (int j = 0; j < cn->u.comp.clauses[i].nifs; j++) {
                ev_scope_upgrade_cells(child, cn->u.comp.clauses[i].ifs[j]);
            }
        }
        ev_scope_upgrade_cells(child, cn->u.comp.elt);
        ev_scope_upgrade_cells(child, cn->u.comp.val);
    }
    cn->u.comp.scope = child;
}

static void ev_resolve_pat(EvScope *sc, EvPattern *pat, int in_loop)
{
    if (!pat) return;
    switch (pat->kind) {
    case EV_PAT_CAPTURE:
        ev_scope_resolve(sc, pat->u.name_node, in_loop);
        break;
    case EV_PAT_VALUE:
        ev_scope_resolve(sc, pat->u.val_expr, in_loop);
        break;
    case EV_PAT_AS:
        ev_resolve_pat(sc, pat->u.asp.inner, in_loop);
        ev_scope_resolve(sc, pat->u.asp.name_node, in_loop);
        break;
    case EV_PAT_OR:
        for (int i = 0; i < pat->u.orp.nalts; i++) ev_resolve_pat(sc, pat->u.orp.alts[i], in_loop);
        break;
    case EV_PAT_SEQ:
        for (int i = 0; i < pat->u.seq.nitems; i++) ev_resolve_pat(sc, pat->u.seq.items[i], in_loop);
        if (pat->u.seq.star_name) ev_scope_resolve(sc, pat->u.seq.star_name, in_loop);
        break;
    case EV_PAT_MAPPING:
        for (int i = 0; i < pat->u.map.npairs; i++) {
            ev_resolve_pat(sc, pat->u.map.keys[i], in_loop);
            ev_resolve_pat(sc, pat->u.map.vals[i], in_loop);
        }
        if (pat->u.map.rest_name) ev_scope_resolve(sc, pat->u.map.rest_name, in_loop);
        break;
    case EV_PAT_CLASS:
        ev_scope_resolve(sc, pat->u.cls.cls_expr, in_loop);
        for (int i = 0; i < pat->u.cls.npos; i++) ev_resolve_pat(sc, pat->u.cls.pos[i], in_loop);
        for (int i = 0; i < pat->u.cls.nkw; i++) ev_resolve_pat(sc, pat->u.cls.kw_pats[i], in_loop);
        break;
    default:
        break;
    }
}

static void ev_upgrade_pat_cells(EvScope *sc, EvPattern *pat)
{
    if (!pat) return;
    switch (pat->kind) {
    case EV_PAT_CAPTURE:
        ev_scope_upgrade_cells(sc, pat->u.name_node);
        break;
    case EV_PAT_VALUE:
        ev_scope_upgrade_cells(sc, pat->u.val_expr);
        break;
    case EV_PAT_AS:
        ev_upgrade_pat_cells(sc, pat->u.asp.inner);
        ev_scope_upgrade_cells(sc, pat->u.asp.name_node);
        break;
    case EV_PAT_OR:
        for (int i = 0; i < pat->u.orp.nalts; i++) ev_upgrade_pat_cells(sc, pat->u.orp.alts[i]);
        break;
    case EV_PAT_SEQ:
        for (int i = 0; i < pat->u.seq.nitems; i++) ev_upgrade_pat_cells(sc, pat->u.seq.items[i]);
        if (pat->u.seq.star_name) ev_scope_upgrade_cells(sc, pat->u.seq.star_name);
        break;
    case EV_PAT_MAPPING:
        for (int i = 0; i < pat->u.map.npairs; i++) {
            ev_upgrade_pat_cells(sc, pat->u.map.keys[i]);
            ev_upgrade_pat_cells(sc, pat->u.map.vals[i]);
        }
        if (pat->u.map.rest_name) ev_scope_upgrade_cells(sc, pat->u.map.rest_name);
        break;
    case EV_PAT_CLASS:
        ev_scope_upgrade_cells(sc, pat->u.cls.cls_expr);
        for (int i = 0; i < pat->u.cls.npos; i++) ev_upgrade_pat_cells(sc, pat->u.cls.pos[i]);
        for (int i = 0; i < pat->u.cls.nkw; i++) ev_upgrade_pat_cells(sc, pat->u.cls.kw_pats[i]);
        break;
    default:
        break;
    }
}

static void ev_scope_resolve(EvScope *sc, EvNode *n, int in_loop)
{
    if (!n) return;
    switch (n->kind) {
    case EV_N_NAME:
        ev_resolve_name(sc, n);
        if (sc->kind == EV_SCOPE_FUNC && n->u.name.id[0] == 's' && strcmp(n->u.name.id, "super") == 0) {
            /* If inside a class method, ensure __class__ cell is captured for 0-arg super() */
            (void)ev_scope_capture(sc, "__class__");
        }
        break;
    case EV_N_SUITE:
        for (int i = 0; i < n->u.seq.len; i++) ev_scope_resolve(sc, n->u.seq.items[i], in_loop);
        break;
    case EV_N_EXPR_STMT:
        ev_scope_resolve(sc, n->u.op.a, in_loop);
        break;
    case EV_N_BREAK:
    case EV_N_CONTINUE:
        if (!in_loop) {
            ev_syntax_err(sc->filename, n->line, n->kind == EV_N_BREAK ? "'break' outside loop" : "'continue' not properly in loop");
        }
        break;
    case EV_N_RETURN:
        if (sc->kind != EV_SCOPE_FUNC) {
            ev_syntax_err(sc->filename, n->line, "'return' outside function");
        }
        ev_scope_resolve(sc, n->u.op.a, in_loop);
        break;
    case EV_N_RAISE:
    case EV_N_ASSERT:
        ev_scope_resolve(sc, n->u.op.a, in_loop);
        ev_scope_resolve(sc, n->u.op.b, in_loop);
        break;
    case EV_N_ASSIGN:
        for (int i = 0; i < n->u.assign.ntargets; i++) ev_scope_resolve(sc, n->u.assign.targets[i], in_loop);
        ev_scope_resolve(sc, n->u.assign.val, in_loop);
        break;
    case EV_N_AUGASSIGN:
        ev_scope_resolve(sc, n->u.aug.target, in_loop);
        ev_scope_resolve(sc, n->u.aug.val, in_loop);
        break;
    case EV_N_ANNASSIGN:
        ev_scope_resolve(sc, n->u.ann.target, in_loop);
        ev_scope_resolve(sc, n->u.ann.ann, in_loop);
        ev_scope_resolve(sc, n->u.ann.val, in_loop);
        break;
    case EV_N_DEL:
        for (int i = 0; i < n->u.seq.len; i++) ev_scope_resolve(sc, n->u.seq.items[i], in_loop);
        break;
    case EV_N_IF:
        ev_scope_resolve(sc, n->u.ifstmt.test, in_loop);
        ev_scope_resolve(sc, n->u.ifstmt.body, in_loop);
        ev_scope_resolve(sc, n->u.ifstmt.orelse, in_loop);
        break;
    case EV_N_WHILE:
        ev_scope_resolve(sc, n->u.ifstmt.test, in_loop);
        ev_scope_resolve(sc, n->u.ifstmt.body, 1);
        ev_scope_resolve(sc, n->u.ifstmt.orelse, in_loop);
        break;
    case EV_N_FOR:
    case EV_N_ASYNC_FOR:
        if (n->kind == EV_N_ASYNC_FOR && !sc->is_async) {
            ev_syntax_err(sc->filename, n->line, "'async for' outside async function");
        }
        ev_scope_resolve(sc, n->u.forstmt.target, in_loop);
        ev_scope_resolve(sc, n->u.forstmt.iter, in_loop);
        ev_scope_resolve(sc, n->u.forstmt.body, 1);
        ev_scope_resolve(sc, n->u.forstmt.orelse, in_loop);
        break;
    case EV_N_TRY:
        ev_scope_resolve(sc, n->u.trystmt.body, in_loop);
        for (int i = 0; i < n->u.trystmt.nhandlers; i++) {
            ev_scope_resolve(sc, n->u.trystmt.handlers[i].type, in_loop);
            ev_scope_resolve(sc, n->u.trystmt.handlers[i].name_node, in_loop);
            ev_scope_resolve(sc, n->u.trystmt.handlers[i].body, in_loop);
        }
        ev_scope_resolve(sc, n->u.trystmt.orelse, in_loop);
        ev_scope_resolve(sc, n->u.trystmt.finalbody, in_loop);
        break;
    case EV_N_WITH:
    case EV_N_ASYNC_WITH:
        if (n->kind == EV_N_ASYNC_WITH && !sc->is_async) {
            ev_syntax_err(sc->filename, n->line, "'async with' outside async function");
        }
        for (int i = 0; i < n->u.withstmt.nitems; i++) {
            ev_scope_resolve(sc, n->u.withstmt.items[i].ctx, in_loop);
            ev_scope_resolve(sc, n->u.withstmt.items[i].target, in_loop);
        }
        ev_scope_resolve(sc, n->u.withstmt.body, in_loop);
        break;
    case EV_N_FUNCDEF:
        ev_scope_resolve(sc, n->u.func.bind_node, in_loop);
        for (int i = 0; i < n->u.func.ndecos; i++) ev_scope_resolve(sc, n->u.func.decos[i], in_loop);
        for (int i = 0; i < n->u.func.params.len; i++) ev_scope_resolve(sc, n->u.func.params.items[i].dflt, in_loop);
        ev_analyze_func_scope(sc, n);
        break;
    case EV_N_LAMBDA:
        for (int i = 0; i < n->u.func.params.len; i++) ev_scope_resolve(sc, n->u.func.params.items[i].dflt, in_loop);
        ev_analyze_func_scope(sc, n);
        break;
    case EV_N_CLASSDEF:
        ev_scope_resolve(sc, n->u.cls.bind_node, in_loop);
        for (int i = 0; i < n->u.cls.ndecos; i++) ev_scope_resolve(sc, n->u.cls.decos[i], in_loop);
        for (int i = 0; i < n->u.cls.nargs; i++) ev_scope_resolve(sc, n->u.cls.args[i].val, in_loop);
        ev_analyze_class_scope(sc, n);
        break;
    case EV_N_IMPORT:
    case EV_N_IMPORT_FROM:
        for (int i = 0; i < n->u.imp.naliases; i++) {
            ev_scope_resolve(sc, n->u.imp.aliases[i].bind_node, in_loop);
        }
        break;
    case EV_N_WALRUS:
        if (sc->kind == EV_SCOPE_COMP) {
            const char *tid = n->u.walrus.target->u.name.id;
            for (EvScope *cs = sc; cs && cs->kind == EV_SCOPE_COMP; cs = cs->parent) {
                if (ev_scope_find_local(cs, tid) >= 0) {
                    ev_syntax_err(sc->filename, n->line, "assignment expression cannot rebind comprehension iteration variable");
                }
            }
        }
        ev_scope_resolve(sc, n->u.walrus.target, in_loop);
        ev_scope_resolve(sc, n->u.walrus.val, in_loop);
        break;
    case EV_N_UNARY:
    case EV_N_STARRED:
        ev_scope_resolve(sc, n->u.op.a, in_loop);
        break;
    case EV_N_YIELD:
    case EV_N_YIELD_FROM:
        if (sc->kind != EV_SCOPE_FUNC && sc->kind != EV_SCOPE_COMP) {
            ev_syntax_err(sc->filename, n->line, "'yield' outside function");
        }
        if (n->kind == EV_N_YIELD_FROM && sc->is_async) {
            ev_syntax_err(sc->filename, n->line, "'yield from' inside async function");
        }
        ev_scope_resolve(sc, n->u.op.a, in_loop);
        break;
    case EV_N_AWAIT:
        if (!sc->is_async) {
            ev_syntax_err(sc->filename, n->line, "'await' outside async function");
        }
        ev_scope_resolve(sc, n->u.op.a, in_loop);
        break;
    case EV_N_BINOP:
    case EV_N_BOOLOP:
        ev_scope_resolve(sc, n->u.op.a, in_loop);
        ev_scope_resolve(sc, n->u.op.b, in_loop);
        break;
    case EV_N_COMPARE:
        ev_scope_resolve(sc, n->u.cmp.left, in_loop);
        for (int i = 0; i < n->u.cmp.len; i++) ev_scope_resolve(sc, n->u.cmp.comparators[i], in_loop);
        break;
    case EV_N_IFEXP:
        ev_scope_resolve(sc, n->u.ifexp.cond, in_loop);
        ev_scope_resolve(sc, n->u.ifexp.body, in_loop);
        ev_scope_resolve(sc, n->u.ifexp.orelse, in_loop);
        break;
    case EV_N_LIST:
    case EV_N_TUPLE:
    case EV_N_SET:
        n->u.seq.star_pos = 0;
        n->u.seq.local_slots = NULL;
        for (int i = 0; i < n->u.seq.len; i++) {
            if (n->u.seq.items[i]->kind == EV_N_STARRED && n->u.seq.star_pos == 0) {
                n->u.seq.star_pos = i + 1;
            }
            ev_scope_resolve(sc, n->u.seq.items[i], in_loop);
        }
        if ((n->kind == EV_N_TUPLE || n->kind == EV_N_LIST) && n->u.seq.star_pos == 0 && n->u.seq.len >= 4) {
            int all_local = 1;
            for (int i = 0; i < n->u.seq.len; i++) {
                EvNode *it = n->u.seq.items[i];
                if (it->kind != EV_N_NAME || it->u.name.var_kind != EV_VAR_LOCAL) {
                    all_local = 0;
                    break;
                }
            }
            if (all_local) {
                int *ls = (int *)rt_alloc_atomic((size_t)n->u.seq.len * sizeof(int));
                for (int i = 0; i < n->u.seq.len; i++) ls[i] = n->u.seq.items[i]->u.name.slot;
                n->u.seq.local_slots = ls;
                rt_gc_wb(&n->u.seq.local_slots);
            }
        }
        break;
    case EV_N_DICT:
        for (int i = 0; i < n->u.dict.len; i++) {
            ev_scope_resolve(sc, n->u.dict.entries[i].key, in_loop);
            ev_scope_resolve(sc, n->u.dict.entries[i].val, in_loop);
        }
        break;
    case EV_N_ATTR:
        n->u.attr.nm = rt_name_c(n->u.attr.attr);
        ev_scope_resolve(sc, n->u.attr.obj, in_loop);
        break;
    case EV_N_SUBSCRIPT:
        ev_scope_resolve(sc, n->u.sub.obj, in_loop);
        ev_scope_resolve(sc, n->u.sub.idx, in_loop);
        break;
    case EV_N_SLICE:
        ev_scope_resolve(sc, n->u.slice.lower, in_loop);
        ev_scope_resolve(sc, n->u.slice.upper, in_loop);
        ev_scope_resolve(sc, n->u.slice.step, in_loop);
        break;
    case EV_N_CALL:
        ev_scope_resolve(sc, n->u.call.callee, in_loop);
        for (int i = 0; i < n->u.call.nargs; i++) ev_scope_resolve(sc, n->u.call.args[i].val, in_loop);
        break;
    case EV_N_JOINED_STR:
        for (int i = 0; i < n->u.fstr.len; i++) {
            if (n->u.fstr.parts[i].is_expr) {
                ev_scope_resolve(sc, n->u.fstr.parts[i].expr, in_loop);
                ev_scope_resolve(sc, n->u.fstr.parts[i].spec, in_loop);
            }
        }
        break;
    case EV_N_LISTCOMP:
    case EV_N_SETCOMP:
    case EV_N_DICTCOMP:
    case EV_N_GENEXP:
        ev_analyze_comp_scope(sc, n);
        break;
    case EV_N_MATCH:
        ev_scope_resolve(sc, n->u.matchstmt.subject, in_loop);
        for (int i = 0; i < n->u.matchstmt.ncases; i++) {
            ev_resolve_pat(sc, n->u.matchstmt.cases[i].pat, in_loop);
            ev_scope_resolve(sc, n->u.matchstmt.cases[i].guard, in_loop);
            ev_scope_resolve(sc, n->u.matchstmt.cases[i].body, in_loop);
        }
        break;
    default:
        break;
    }
}

/* Upgrade EV_VAR_LOCAL -> EV_VAR_CELL for locals captured by nested scopes */
static void ev_scope_upgrade_cells(EvScope *sc, EvNode *n)
{
    if (!n) return;
    switch (n->kind) {
    case EV_N_NAME:
        if (n->u.name.var_kind == EV_VAR_LOCAL && n->u.name.slot >= 0 && sc->is_cell[n->u.name.slot]) {
            n->u.name.var_kind = EV_VAR_CELL;
        }
        break;
    case EV_N_SUITE:
    case EV_N_DEL:
    case EV_N_LIST:
    case EV_N_TUPLE:
    case EV_N_SET:
        for (int i = 0; i < n->u.seq.len; i++) ev_scope_upgrade_cells(sc, n->u.seq.items[i]);
        if ((n->kind == EV_N_TUPLE || n->kind == EV_N_LIST) && n->u.seq.local_slots) {
            for (int i = 0; i < n->u.seq.len; i++) {
                if (sc->is_cell[n->u.seq.local_slots[i]]) {
                    n->u.seq.local_slots = NULL;
                    break;
                }
            }
        }
        break;
    case EV_N_EXPR_STMT:
    case EV_N_RETURN:
    case EV_N_UNARY:
    case EV_N_STARRED:
    case EV_N_YIELD:
    case EV_N_YIELD_FROM:
    case EV_N_AWAIT:
        ev_scope_upgrade_cells(sc, n->u.op.a);
        break;
    case EV_N_RAISE:
    case EV_N_ASSERT:
    case EV_N_BINOP:
    case EV_N_BOOLOP:
        ev_scope_upgrade_cells(sc, n->u.op.a);
        ev_scope_upgrade_cells(sc, n->u.op.b);
        break;
    case EV_N_ASSIGN:
        for (int i = 0; i < n->u.assign.ntargets; i++) ev_scope_upgrade_cells(sc, n->u.assign.targets[i]);
        ev_scope_upgrade_cells(sc, n->u.assign.val);
        break;
    case EV_N_AUGASSIGN:
        ev_scope_upgrade_cells(sc, n->u.aug.target);
        ev_scope_upgrade_cells(sc, n->u.aug.val);
        break;
    case EV_N_ANNASSIGN:
        ev_scope_upgrade_cells(sc, n->u.ann.target);
        ev_scope_upgrade_cells(sc, n->u.ann.ann);
        ev_scope_upgrade_cells(sc, n->u.ann.val);
        break;
    case EV_N_IF:
    case EV_N_WHILE:
        ev_scope_upgrade_cells(sc, n->u.ifstmt.test);
        ev_scope_upgrade_cells(sc, n->u.ifstmt.body);
        ev_scope_upgrade_cells(sc, n->u.ifstmt.orelse);
        break;
    case EV_N_FOR:
    case EV_N_ASYNC_FOR:
        ev_scope_upgrade_cells(sc, n->u.forstmt.target);
        ev_scope_upgrade_cells(sc, n->u.forstmt.iter);
        ev_scope_upgrade_cells(sc, n->u.forstmt.body);
        ev_scope_upgrade_cells(sc, n->u.forstmt.orelse);
        break;
    case EV_N_TRY:
        ev_scope_upgrade_cells(sc, n->u.trystmt.body);
        for (int i = 0; i < n->u.trystmt.nhandlers; i++) {
            ev_scope_upgrade_cells(sc, n->u.trystmt.handlers[i].type);
            ev_scope_upgrade_cells(sc, n->u.trystmt.handlers[i].name_node);
            ev_scope_upgrade_cells(sc, n->u.trystmt.handlers[i].body);
        }
        ev_scope_upgrade_cells(sc, n->u.trystmt.orelse);
        ev_scope_upgrade_cells(sc, n->u.trystmt.finalbody);
        break;
    case EV_N_WITH:
    case EV_N_ASYNC_WITH:
        for (int i = 0; i < n->u.withstmt.nitems; i++) {
            ev_scope_upgrade_cells(sc, n->u.withstmt.items[i].ctx);
            ev_scope_upgrade_cells(sc, n->u.withstmt.items[i].target);
        }
        ev_scope_upgrade_cells(sc, n->u.withstmt.body);
        break;
    case EV_N_FUNCDEF:
        ev_scope_upgrade_cells(sc, n->u.func.bind_node);
        for (int i = 0; i < n->u.func.ndecos; i++) ev_scope_upgrade_cells(sc, n->u.func.decos[i]);
        for (int i = 0; i < n->u.func.params.len; i++) ev_scope_upgrade_cells(sc, n->u.func.params.items[i].dflt);
        break;
    case EV_N_LAMBDA:
        for (int i = 0; i < n->u.func.params.len; i++) ev_scope_upgrade_cells(sc, n->u.func.params.items[i].dflt);
        break;
    case EV_N_CLASSDEF:
        ev_scope_upgrade_cells(sc, n->u.cls.bind_node);
        for (int i = 0; i < n->u.cls.ndecos; i++) ev_scope_upgrade_cells(sc, n->u.cls.decos[i]);
        for (int i = 0; i < n->u.cls.nargs; i++) ev_scope_upgrade_cells(sc, n->u.cls.args[i].val);
        break;
    case EV_N_IMPORT:
    case EV_N_IMPORT_FROM:
        for (int i = 0; i < n->u.imp.naliases; i++) ev_scope_upgrade_cells(sc, n->u.imp.aliases[i].bind_node);
        break;
    case EV_N_WALRUS:
        ev_scope_upgrade_cells(sc, n->u.walrus.target);
        ev_scope_upgrade_cells(sc, n->u.walrus.val);
        break;
    case EV_N_COMPARE:
        ev_scope_upgrade_cells(sc, n->u.cmp.left);
        for (int i = 0; i < n->u.cmp.len; i++) ev_scope_upgrade_cells(sc, n->u.cmp.comparators[i]);
        break;
    case EV_N_IFEXP:
        ev_scope_upgrade_cells(sc, n->u.ifexp.cond);
        ev_scope_upgrade_cells(sc, n->u.ifexp.body);
        ev_scope_upgrade_cells(sc, n->u.ifexp.orelse);
        break;
    case EV_N_DICT:
        for (int i = 0; i < n->u.dict.len; i++) {
            ev_scope_upgrade_cells(sc, n->u.dict.entries[i].key);
            ev_scope_upgrade_cells(sc, n->u.dict.entries[i].val);
        }
        break;
    case EV_N_ATTR:
        ev_scope_upgrade_cells(sc, n->u.attr.obj);
        break;
    case EV_N_SUBSCRIPT:
        ev_scope_upgrade_cells(sc, n->u.sub.obj);
        ev_scope_upgrade_cells(sc, n->u.sub.idx);
        break;
    case EV_N_SLICE:
        ev_scope_upgrade_cells(sc, n->u.slice.lower);
        ev_scope_upgrade_cells(sc, n->u.slice.upper);
        ev_scope_upgrade_cells(sc, n->u.slice.step);
        break;
    case EV_N_CALL:
        ev_scope_upgrade_cells(sc, n->u.call.callee);
        for (int i = 0; i < n->u.call.nargs; i++) ev_scope_upgrade_cells(sc, n->u.call.args[i].val);
        break;
    case EV_N_JOINED_STR:
        for (int i = 0; i < n->u.fstr.len; i++) {
            if (n->u.fstr.parts[i].is_expr) {
                ev_scope_upgrade_cells(sc, n->u.fstr.parts[i].expr);
                ev_scope_upgrade_cells(sc, n->u.fstr.parts[i].spec);
            }
        }
        break;
    case EV_N_LISTCOMP:
    case EV_N_SETCOMP:
    case EV_N_DICTCOMP:
    case EV_N_GENEXP:
        ev_scope_upgrade_cells(sc, n->u.comp.clauses[0].iter);
        break;
    case EV_N_MATCH:
        ev_scope_upgrade_cells(sc, n->u.matchstmt.subject);
        for (int i = 0; i < n->u.matchstmt.ncases; i++) {
            ev_upgrade_pat_cells(sc, n->u.matchstmt.cases[i].pat);
            ev_scope_upgrade_cells(sc, n->u.matchstmt.cases[i].guard);
            ev_scope_upgrade_cells(sc, n->u.matchstmt.cases[i].body);
        }
        break;
    default:
        break;
    }
}

/* =========================================================================
 * Stage 4: Evaluator directly on Canopy's rt_val Runtime
 * ========================================================================= */

enum {
    EV_FLOW_NONE = 0,
    EV_FLOW_RETURN = 1,
    EV_FLOW_BREAK = 2,
    EV_FLOW_CONTINUE = 3
};

typedef struct {
    int flow;
    rt_val val;
} EvRes;

static EvRes ev_res_none(void)
{
    EvRes r;
    r.flow = EV_FLOW_NONE;
    r.val = rt_val_none();
    return r;
}

struct EvFrame {
    EvScope *scope;
    rt_val globals;     /* RT_T_DICT or RT_T_NONE (live Canopy rt_globals) */
    rt_val locals;      /* RT_T_NONE (same as globals) or mapping */
    rt_val builtins;    /* RT_T_DICT or RT_T_OBJ (module) */
    rt_val *slots;      /* local values or cell rt_vals */
    rt_val *frees;      /* captured cell rt_vals */
    int mode;           /* EV_MODE_EVAL / EXEC / SINGLE */
    EvFrame *prev;
};

static _Thread_local EvFrame *ev_cur_frame;
static _Thread_local int ev_stack_slots_used;
static rt_rlock ev_init_lock = RT_RLOCK_INIT;
static const rt_name *ev_nm_builtins;
static const rt_name *ev_nm_name;
static const rt_name *ev_nm_package;
static const rt_name *ev_nm_spec;
static const rt_name *ev_nm_annotations;
static const rt_name *ev_nm_dict;
static const rt_name *ev_nm_all;

typedef struct {
    rt_obj hdr;
    EvNode *func_node;
    EvScope *scope;
    rt_val globals;
    rt_val builtins;
    rt_val *free_cells;
    int nfree;
} EvFuncEnv;

static rt_class ev_func_env_cls = { .name = "_eval_func_env", .ready = RT_CLS_BUILTIN };

/* Proxy object for dynamic super(cls, self) inside evaluated classes */
typedef struct {
    rt_obj hdr;
    rt_val cls;
    rt_val self;
} EvSuperObj;

static rt_class ev_super_cls;

static rt_val ev_super_getattr(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_val_is_obj(a[0]) || rt_val_obj_ptr(a[0])->cls != &ev_super_cls) {
        rt_fail("TypeError", "super.__getattr__ invalid arguments");
    }
    EvSuperObj *so = (EvSuperObj *)rt_val_obj_ptr(a[0]);
    const rt_name *nm = rt_name_of_val(a[1]);
    return rt_super_attr_v(so->cls, so->self, nm);
}

static rt_val ev_make_super(rt_val cls, rt_val self)
{
    return rt_super_new_v(cls, self);
}

/* Map/filter lightweight iterators inside eval builtins (zero dependency on rt_core_itertools) */
typedef struct {
    rt_obj hdr;
    rt_val fn;
    rt_iter *its;
    int nits;
    int is_filter;
} EvIterObj;

static rt_class ev_iter_cls;

static rt_val ev_iter_self(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "__iter__() takes no arguments");
    return a[0];
}

static rt_val ev_iter_next(rt_val *a, int64_t n)
{
    if (n != 1 || !rt_val_is_obj(a[0]) || rt_val_obj_ptr(a[0])->cls != &ev_iter_cls) {
        rt_fail("TypeError", "expected iterator");
    }
    EvIterObj *io = (EvIterObj *)rt_val_obj_ptr(a[0]);
    if (io->is_filter) {
        rt_val item;
        while (rt_iter_next(&io->its[0], &item)) {
            rt_val keep = (rt_val_is_none(io->fn)) ? item : rt_val_call(io->fn, &item, 1);
            if (rt_vtruthy(keep)) return item;
        }
        rt_raise_val(rt_exc_make(&rt_exc_StopIteration, 0, NULL));
    } else {
        rt_val *args = (rt_val *)rt_alloc((size_t)(io->nits > 0 ? io->nits : 1) * sizeof(rt_val));
        for (int i = 0; i < io->nits; i++) {
            if (!rt_iter_next(&io->its[i], &args[i])) {
                rt_raise_val(rt_exc_make(&rt_exc_StopIteration, 0, NULL));
            }
        }
        return rt_val_call(io->fn, args, io->nits);
    }
}

static rt_val ev_builtins_dict_val(void);
static rt_val ev_eval_expr(EvFrame *F, EvNode *n);
static EvRes ev_exec_stmt(EvFrame *F, EvNode *n);
static EvRes ev_exec_suite(EvFrame *F, EvNode *suite);

/* ---- Builtins dictionary for evaluated code ---- */

static rt_val ev_bi_print_impl(rt_val *a, int64_t n)
{
    (void)n;
    /* sig: (*objects, sep=' ', end='\n', file=None, flush=False) */
    rt_val sep = a[0];
    rt_val end = a[1];
    rt_val file = a[2];
    rt_val flush = a[3];
    rt_val objs = a[4]; /* tuple from *objects */
    rt_str sep_s = RT_STR(" ");
    rt_str end_s = RT_STR("\n");
    if (rt_val_is_str(sep)) sep_s = *rt_val_str_ptr(sep);
    else if (!rt_val_is_none(sep) && !rt_val_is_dummy(sep)) rt_fail("TypeError", "sep must be None or a string");
    if (rt_val_is_str(end)) end_s = *rt_val_str_ptr(end);
    else if (!rt_val_is_none(end) && !rt_val_is_dummy(end)) rt_fail("TypeError", "end must be None or a string");
    if (rt_val_is_dummy(file)) file = rt_val_none();
    rt_bool fl = (!rt_val_is_dummy(flush)) ? rt_vtruthy(flush) : false;
    rt_list *l = rt_list_new();
    if (rt_val_is_tuple(objs)) {
        for (int64_t i = 0; i < rt_val_tuple_ptr(objs)->len; i++) rt_list_append(l, rt_val_tuple_ptr(objs)->items[i]);
    }
    rt_print_file(l, sep_s, end_s, file, fl);
    return rt_val_none();
}

static rt_val ev_bi_len(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "len() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_int(rt_val_len(a[0]));
}

static rt_val ev_bi_abs(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "abs() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_abs(a[0]);
}

static rt_val ev_bi_repr(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "repr() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_str(rt_val_repr(a[0]));
}

static rt_val ev_bi_ord(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "ord() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_int(rt_ord_val(a[0]));
}

static rt_val ev_bi_chr(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "chr() takes exactly one argument (%lld given)", (long long)n);
    if (!rt_val_is_int(a[0]) && !rt_val_is_bool(a[0])) rt_fail("TypeError", "chr() argument must be an integer");
    return rt_val_str(rt_chr(rt_val_i48(a[0])));
}

static rt_val ev_bi_isinstance(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "isinstance expected 2 arguments, got %lld", (long long)n);
    return rt_val_bool(rt_f3_isinstance(a[0], a[1]));
}

static rt_val ev_bi_issubclass(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "issubclass expected 2 arguments, got %lld", (long long)n);
    return rt_val_bool(rt_issubclass(a[0], a[1]));
}

static rt_val ev_bi_hasattr(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "hasattr expected 2 arguments, got %lld", (long long)n);
    return rt_val_bool(rt_val_hasattr(a[0], rt_name_of_val(a[1])));
}

static rt_val ev_bi_getattr(rt_val *a, int64_t n)
{
    if (n == 2) return rt_val_getattr(a[0], rt_name_of_val(a[1]));
    if (n == 3) return rt_val_getattr_default(a[0], rt_name_of_val(a[1]), a[2]);
    rt_fail_fmt("TypeError", "getattr expected 2 or 3 arguments, got %lld", (long long)n);
}

static rt_val ev_bi_setattr(rt_val *a, int64_t n)
{
    if (n != 3) rt_fail_fmt("TypeError", "setattr expected 3 arguments, got %lld", (long long)n);
    rt_val_setattr(a[0], rt_name_of_val(a[1]), a[2]);
    return rt_val_none();
}

static rt_val ev_bi_delattr(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "delattr expected 2 arguments, got %lld", (long long)n);
    rt_val_delattr(a[0], rt_name_of_val(a[1]));
    return rt_val_none();
}

static rt_val ev_bi_sum(rt_val *a, int64_t n)
{
    /* sig: (iterable, /, start=0) */
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "sum() takes at most 2 arguments (%lld given)", (long long)n);
    if (n == 1 || (rt_val_is_int(a[1]) && rt_val_i48(a[1]) == 0)) return rt_val_sum(a[0]);
    if (rt_val_is_str(a[1])) rt_fail("TypeError", "sum() can't sum strings [use ''.join(seq) instead]");
    if (rt_val_is_bytes(a[1])) rt_fail("TypeError", "sum() can't sum bytes [use b''.join(seq) instead]");
    if (rt_val_is_bytearray(a[1])) rt_fail("TypeError", "sum() can't sum bytearray [use b''.join(seq) instead]");
    rt_val acc = a[1];
    rt_iter it = rt_val_iter(a[0]);
    rt_val x;
    while (rt_iter_next(&it, &x)) acc = rt_vadd(acc, x);
    return acc;
}

static rt_val ev_bi_sorted_impl(rt_val *a, int64_t n)
{
    /* sig: (iterable, /, *, key=None, reverse=False) */
    (void)n;
    rt_val key = (rt_val_is_dummy(a[1])) ? rt_val_none() : a[1];
    rt_bool rev = (rt_val_is_dummy(a[2])) ? false : rt_vtruthy(a[2]);
    return rt_sorted(a[0], key, rev);
}

static rt_val ev_bi_min_impl(rt_val *a, int64_t n)
{
    /* sig: (*args, key=None, default=DUMMY) */
    (void)n;
    rt_val key = (rt_val_is_dummy(a[0])) ? rt_val_none() : a[0];
    rt_bool has_def = (!rt_val_is_dummy(a[1]));
    rt_val dflt = has_def ? a[1] : rt_val_none();
    rt_tuple *args = rt_val_tuple_ptr(a[2]);
    if (args->len == 0) rt_fail("TypeError", "min expected at least 1 argument, got 0");
    if (args->len == 1) return rt_minmax_key(args->items[0], key, false, has_def, dflt);
    if (has_def) rt_fail("TypeError", "Cannot specify a default for min() with multiple positional arguments");
    return rt_minmax_args_key(args->len, args->items, key, false);
}

static rt_val ev_bi_max_impl(rt_val *a, int64_t n)
{
    (void)n;
    rt_val key = (rt_val_is_dummy(a[0])) ? rt_val_none() : a[0];
    rt_bool has_def = (!rt_val_is_dummy(a[1]));
    rt_val dflt = has_def ? a[1] : rt_val_none();
    rt_tuple *args = rt_val_tuple_ptr(a[2]);
    if (args->len == 0) rt_fail("TypeError", "max expected at least 1 argument, got 0");
    if (args->len == 1) return rt_minmax_key(args->items[0], key, true, has_def, dflt);
    if (has_def) rt_fail("TypeError", "Cannot specify a default for max() with multiple positional arguments");
    return rt_minmax_args_key(args->len, args->items, key, true);
}

static rt_val ev_bi_any(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "any() takes exactly one argument (%lld given)", (long long)n);
    rt_iter it = rt_val_iter(a[0]);
    rt_val x;
    while (rt_iter_next(&it, &x)) if (rt_vtruthy(x)) return rt_val_bool(true);
    return rt_val_bool(false);
}

static rt_val ev_bi_all(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "all() takes exactly one argument (%lld given)", (long long)n);
    rt_iter it = rt_val_iter(a[0]);
    rt_val x;
    while (rt_iter_next(&it, &x)) if (!rt_vtruthy(x)) return rt_val_bool(false);
    return rt_val_bool(true);
}

static rt_val ev_bi_iter(rt_val *a, int64_t n)
{
    if (n == 1) return rt_iter_builtin(a[0], 0, rt_val_none());
    if (n == 2) return rt_iter_builtin(a[0], 1, a[1]);
    rt_fail_fmt("TypeError", "iter expected at most 2 arguments, got %lld", (long long)n);
}

static rt_val ev_bi_aiter(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "aiter() takes exactly one argument (%lld given)", (long long)n);
    return rt_aiter(a[0]);
}

static rt_val ev_bi_anext(rt_val *a, int64_t n)
{
    if (n == 1) return rt_anext(a[0]);
    if (n == 2) {
        rt_fail("NotImplementedError", "2-argument anext(ait, default) in eval/exec is not implemented yet");
    }
    rt_fail_fmt("TypeError", "anext expected at most 2 arguments, got %lld", (long long)n);
}

static rt_val ev_bi_next(rt_val *a, int64_t n)
{
    if (n == 1) return rt_next_builtin(a[0], 0, rt_val_none());
    if (n == 2) return rt_next_builtin(a[0], 1, a[1]);
    rt_fail_fmt("TypeError", "next expected at most 2 arguments, got %lld", (long long)n);
}

static rt_val ev_bi_enumerate_impl(rt_val *a, int64_t n)
{
    (void)n;
    rt_pint start = rt_range_arg(a[1]);
    return rt_iter_wrap(rt_iter_enumerate(rt_val_iter(a[0]), start), 0);
}

static rt_val ev_bi_zip_impl(rt_val *a, int64_t n)
{
    /* sig: (*iterables, strict=False) */
    (void)n;
    rt_bool strict = (rt_val_is_dummy(a[0])) ? false : rt_vtruthy(a[0]);
    rt_tuple *its_t = rt_val_tuple_ptr(a[1]);
    rt_iter *subs = its_t->len > 0 ? (rt_iter *)rt_alloc((size_t)its_t->len * sizeof(rt_iter)) : NULL;
    for (int64_t i = 0; i < its_t->len; i++) subs[i] = rt_val_iter(its_t->items[i]);
    return rt_iter_wrap(rt_iter_zip(its_t->len, subs, strict), 1);
}

static rt_val ev_bi_reversed(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "reversed expected 1 argument, got %lld", (long long)n);
    return rt_iter_wrap(rt_iter_reversed(a[0]), 2);
}

static rt_val ev_bi_map(rt_val *a, int64_t n)
{
    if (n < 2) rt_fail("TypeError", "map() must have at least two arguments.");
    EvIterObj *io = (EvIterObj *)rt_obj_new(&ev_iter_cls, sizeof *io);
    io->fn = a[0];
    io->nits = (int)(n - 1);
    io->its = (rt_iter *)rt_alloc((size_t)io->nits * sizeof(rt_iter));
    for (int i = 0; i < io->nits; i++) io->its[i] = rt_val_iter(a[i + 1]);
    io->is_filter = 0;
    return rt_val_obj(&io->hdr);
}

static rt_val ev_bi_filter(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "filter expected 2 arguments, got %lld", (long long)n);
    EvIterObj *io = (EvIterObj *)rt_obj_new(&ev_iter_cls, sizeof *io);
    io->fn = a[0];
    io->nits = 1;
    io->its = (rt_iter *)rt_alloc(sizeof(rt_iter));
    io->its[0] = rt_val_iter(a[1]);
    io->is_filter = 1;
    return rt_val_obj(&io->hdr);
}

static rt_val ev_bi_format(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "format() takes 1 or 2 arguments (%lld given)", (long long)n);
    rt_str spec = RT_STR("");
    if (n == 2) {
        rt_val sp = a[1];
        if (!rt_unwrap_str(&sp)) rt_fail("TypeError", "format() argument 2 must be str");
        spec = *rt_val_str_ptr(sp);
    }
    return rt_val_str(rt_val_format(a[0], spec));
}

static rt_val ev_bi_vars(rt_val *a, int64_t n)
{
    if (n == 0) {
        if (ev_cur_frame && rt_val_is_dict(ev_cur_frame->locals)) return ev_cur_frame->locals;
        if (ev_cur_frame && rt_val_is_dict(ev_cur_frame->globals)) return ev_cur_frame->globals;
        return rt_val_dict(rt_dict_new());
    }
    if (n == 1) return rt_val_getattr(a[0], rt_name_c("__dict__"));
    rt_fail_fmt("TypeError", "vars expected at most 1 argument, got %lld", (long long)n);
}

static rt_val ev_bi_globals(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "globals() takes no arguments (%lld given)", (long long)n);
    if (ev_cur_frame && rt_val_is_dict(ev_cur_frame->globals)) return ev_cur_frame->globals;
    return rt_val_dict(rt_dict_new());
}

static rt_val ev_bi_locals(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "locals() takes no arguments (%lld given)", (long long)n);
    if (!ev_cur_frame) return rt_val_dict(rt_dict_new());
    if (ev_cur_frame->scope->kind == EV_SCOPE_FUNC) {
        rt_dict *d = rt_dict_new();
        EvScope *sc = ev_cur_frame->scope;
        for (int i = 0; i < sc->nlocals; i++) {
            rt_val v = ev_cur_frame->slots[i];
            if (sc->is_cell[i]) {
                rt_list *cl = rt_val_as_list(v);
                v = cl->u.v[0];
            }
            if (!rt_val_is_dummy(v)) rt_dict_set(d, cstr_val(sc->locals[i]), v);
        }
        return rt_val_dict(d);
    }
    if (!rt_val_is_none(ev_cur_frame->locals)) return ev_cur_frame->locals;
    if (rt_val_is_dict(ev_cur_frame->globals)) return ev_cur_frame->globals;
    return rt_val_dict(rt_dict_new());
}

static rt_val ev_bi_super(rt_val *a, int64_t n)
{
    if (n == 0) {
        if (!ev_cur_frame || ev_cur_frame->scope->kind != EV_SCOPE_FUNC) {
            rt_fail("RuntimeError", "super(): no arguments");
        }
        int cidx = ev_scope_find_free(ev_cur_frame->scope, "__class__");
        if (cidx < 0 || ev_cur_frame->scope->nlocals < 1) {
            rt_fail("RuntimeError", "super(): __class__ cell not found");
        }
        rt_val cls = rt_cell_get(ev_cur_frame->frees[cidx], "__class__", 1);
        rt_val self = ev_cur_frame->slots[0];
        if (ev_cur_frame->scope->is_cell[0]) self = rt_cell_get(self, ev_cur_frame->scope->locals[0], 0);
        if (rt_val_is_dummy(self)) rt_fail("RuntimeError", "super(): arg[0] deleted");
        return ev_make_super(cls, self);
    }
    if (n == 2) {
        return ev_make_super(a[0], a[1]);
    }
    rt_fail_fmt("TypeError", "super() takes 0 or 2 arguments (%lld given)", (long long)n);
}

static rt_atomic_u32 ev_types_inited;
static rt_atomic_u32 ev_builtins_inited;
static rt_val ev_builtins_cache;
static rt_val ev_enum_defaults[1];

static rt_val ev_code_repr(rt_val *a, int64_t n)
{
    if (n != 1 || !rt_val_is_obj(a[0]) || rt_val_obj_ptr(a[0])->cls != &rt_type_code) {
        return cstr_val("<code object>");
    }
    EvCode *c = (EvCode *)rt_val_obj_ptr(a[0]);
    char buf[256];
    snprintf(buf, sizeof buf, "<code object %s at %p, file \"%s\", line %d>",
             c->name ? c->name : "<module>", (void *)c,
             c->filename ? c->filename : "<string>", c->firstlineno);
    return cstr_val(buf);
}

static rt_val ev_str_tuple(const char *const *arr, int n)
{
    rt_tuple *t = rt_tuple_new_exact(n);
    size_t bsz = sizeof(rt_tuple) + (size_t)n * sizeof(rt_val);
    for (int i = 0; i < n; i++) {
        rt_val v = cstr_val(arr[i]);
        t->items[i] = v;
        rt_gc_wb_buf_val(t, bsz, &t->items[i], v);
    }
    return rt_val_tuple(t);
}

static rt_val ev_code_getattr(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_val_is_obj(a[0]) || rt_val_obj_ptr(a[0])->cls != &rt_type_code) {
        rt_fail("TypeError", "code.__getattr__ invalid arguments");
    }
    EvCode *c = (EvCode *)rt_val_obj_ptr(a[0]);
    const rt_name *nm = rt_name_of_val(a[1]);
    const char *s = nm->s.p;
    if (strcmp(s, "co_filename") == 0) return cstr_val(c->filename ? c->filename : "<string>");
    if (strcmp(s, "co_name") == 0) return cstr_val(c->name ? c->name : "<module>");
    if (strcmp(s, "co_qualname") == 0) return cstr_val(c->qualname ? c->qualname : (c->name ? c->name : "<module>"));
    if (strcmp(s, "co_firstlineno") == 0) return rt_val_int(c->firstlineno);
    if (strcmp(s, "co_argcount") == 0) return rt_val_int(c->scope ? c->scope->nparams_pos : 0);
    if (strcmp(s, "co_posonlyargcount") == 0) return rt_val_int(c->scope ? c->scope->nparams_posonly : 0);
    if (strcmp(s, "co_kwonlyargcount") == 0) return rt_val_int(c->scope ? c->scope->nparams_kwonly : 0);
    if (strcmp(s, "co_nlocals") == 0) return rt_val_int(c->scope ? c->scope->nlocals : 0);
    if (strcmp(s, "co_flags") == 0) return rt_val_int(0);
    if (strcmp(s, "co_code") == 0) return rt_bytes_lit("", 0);
    if (strcmp(s, "co_consts") == 0) return rt_val_tuple(rt_tuple_empty());
    if (strcmp(s, "co_varnames") == 0) {
        return c->scope ? ev_str_tuple(c->scope->locals, c->scope->nlocals) : rt_val_tuple(rt_tuple_empty());
    }
    if (strcmp(s, "co_names") == 0) {
        return c->scope ? ev_str_tuple(c->scope->ref_names, c->scope->nref_names) : rt_val_tuple(rt_tuple_empty());
    }
    if (strcmp(s, "co_freevars") == 0) {
        if (!c->scope || c->scope->nfrees == 0) return rt_val_tuple(rt_tuple_empty());
        int n = c->scope->nfrees;
        rt_tuple *t = rt_tuple_new_exact(n);
        size_t bsz = sizeof(rt_tuple) + (size_t)n * sizeof(rt_val);
        for (int i = 0; i < n; i++) {
            rt_val v = cstr_val(c->scope->frees[i].name);
            t->items[i] = v;
            rt_gc_wb_buf_val(t, bsz, &t->items[i], v);
        }
        return rt_val_tuple(t);
    }
    if (strcmp(s, "co_cellvars") == 0) {
        if (!c->scope) return rt_val_tuple(rt_tuple_empty());
        int cnt = 0;
        for (int i = 0; i < c->scope->nlocals; i++) if (c->scope->is_cell[i]) cnt++;
        rt_tuple *t = rt_tuple_new_exact(cnt);
        size_t bsz = sizeof(rt_tuple) + (size_t)cnt * sizeof(rt_val);
        int k = 0;
        for (int i = 0; i < c->scope->nlocals; i++) if (c->scope->is_cell[i]) {
            rt_val v = cstr_val(c->scope->locals[i]);
            t->items[k] = v;
            rt_gc_wb_buf_val(t, bsz, &t->items[k], v);
            k++;
        }
        return rt_val_tuple(t);
    }
    rt_attr_fail_obj(&rt_type_code, s);
}

static rt_slot ev_code_slots[] = { RT_SLOT("__repr__"), RT_SLOT("__getattr__"), RT_SLOT("replace"), RT_SLOT("co_positions"), RT_SLOT("co_lines") };
static rt_slot ev_super_slots[] = { RT_SLOT("__getattr__") };
static rt_slot ev_iter_slots[] = { RT_SLOT("__iter__"), RT_SLOT("__next__") };

static void ev_init_types(void)
{
    if (RT_ATOMIC_LOAD_ACQ(&ev_types_inited)) return;
    bool mt = rt_mt_is_active();
    if (mt) rt_lock_acquire(&ev_init_lock);
    if (RT_ATOMIC_LOAD_ACQ(&ev_types_inited)) {
        if (mt) rt_lock_release(&ev_init_lock);
        return;
    }

    ev_nm_builtins = rt_name_c("__builtins__");
    ev_nm_name = rt_name_c("__name__");
    ev_nm_package = rt_name_c("__package__");
    ev_nm_spec = rt_name_c("__spec__");
    ev_nm_annotations = rt_name_c("__annotations__");
    ev_nm_dict = rt_name_c("__dict__");
    ev_nm_all = rt_name_c("__all__");

    rt_gc_add_root(&ev_builtins_cache, sizeof ev_builtins_cache);
    rt_gc_add_root(ev_enum_defaults, sizeof ev_enum_defaults);

    /* Attach __repr__ and __getattr__ to shared rt_type_code */
    rt_type_code.slots = ev_code_slots;
    rt_type_code.nslots = 5;
    rt_type_code.ready &= ~RT_CLS_READY;
    static const char *const cnames[] = { "__repr__", "__getattr__", "replace", "co_positions", "co_lines" };
    rt_val cfns[5];
    cfns[0] = rt_val_func(rt_func_new(ev_code_repr, "code.__repr__", -1, 0, NULL));
    cfns[1] = rt_val_func(rt_func_new(ev_code_getattr, "code.__getattr__", -1, 0, NULL));
    cfns[2] = rt_val_func(&rt_code_fn_replace);
    cfns[3] = rt_val_func(&rt_code_fn_co_positions);
    cfns[4] = rt_val_func(&rt_code_fn_co_lines);
    rt_class_define(&rt_type_code, cnames, cfns, 5);

    ev_super_cls.name = "super";
    ev_super_cls.slots = ev_super_slots;
    ev_super_cls.nslots = 1;
    ev_super_cls.ready = RT_CLS_BUILTIN;
    static const char *const snames[] = { "__getattr__" };
    rt_val sfns[1];
    sfns[0] = rt_val_func(rt_func_new(ev_super_getattr, "super.__getattr__", -1, 0, NULL));
    rt_class_define(&ev_super_cls, snames, sfns, 1);

    ev_iter_cls.name = "iterator";
    ev_iter_cls.slots = ev_iter_slots;
    ev_iter_cls.nslots = 2;
    ev_iter_cls.ready = RT_CLS_BUILTIN;
    static const char *const inames[] = { "__iter__", "__next__" };
    rt_val ifns[2];
    ifns[0] = rt_val_func(rt_func_new(ev_iter_self, "iterator.__iter__", -1, 0, NULL));
    ifns[1] = rt_val_func(rt_func_new(ev_iter_next, "iterator.__next__", -1, 0, NULL));
    rt_class_define(&ev_iter_cls, inames, ifns, 2);

    RT_ATOMIC_STORE_REL(&ev_types_inited, 1u);
    if (mt) rt_lock_release(&ev_init_lock);
}

static rt_val ev_builtins_dict_val(void)
{
    ev_init_types();
    if (RT_ATOMIC_LOAD_ACQ(&ev_builtins_inited)) return ev_builtins_cache;
    bool mt = rt_mt_is_active();
    if (mt) rt_lock_acquire(&ev_init_lock);
    if (RT_ATOMIC_LOAD_ACQ(&ev_builtins_inited)) {
        rt_val res = ev_builtins_cache;
        if (mt) rt_lock_release(&ev_init_lock);
        return res;
    }
    rt_dict *d = rt_dict_new();
    rt_val bv = rt_val_dict(d);

    /* Core functions with keyword signatures */
    static const char *const print_pn[] = { "sep", "end", "file", "flush" };
    static const uint8_t print_kwd[] = { 1, 1, 1, 1 };
    static const rt_sig print_sig = { 0, 4, 1, 0, print_kwd, NULL, NULL };
    rt_dict_set(d, cstr_val("print"), rt_val_func(rt_func_new_sig(ev_bi_print_impl, "print", 0, 0, NULL, print_pn, &print_sig)));

    static const char *const sorted_pn[] = { "iterable", "key", "reverse" };
    static const uint8_t sorted_kwd[] = { 1, 1 };
    static const rt_sig sorted_sig = { 1, 2, 0, 0, sorted_kwd, NULL, NULL };
    rt_dict_set(d, cstr_val("sorted"), rt_val_func(rt_func_new_sig(ev_bi_sorted_impl, "sorted", 1, 0, NULL, sorted_pn, &sorted_sig)));

    static const char *const mm_pn[] = { "key", "default" };
    static const uint8_t mm_kwd[] = { 1, 1 };
    static const rt_sig mm_sig = { 0, 2, 1, 0, mm_kwd, NULL, NULL };
    rt_dict_set(d, cstr_val("min"), rt_val_func(rt_func_new_sig(ev_bi_min_impl, "min", 0, 0, NULL, mm_pn, &mm_sig)));
    rt_dict_set(d, cstr_val("max"), rt_val_func(rt_func_new_sig(ev_bi_max_impl, "max", 0, 0, NULL, mm_pn, &mm_sig)));

    static const char *const enum_pn[] = { "iterable", "start" };
    ev_enum_defaults[0] = rt_val_int(0);
    rt_dict_set(d, cstr_val("enumerate"), rt_val_func(rt_func_new_pn(ev_bi_enumerate_impl, "enumerate", 2, 1, ev_enum_defaults, enum_pn)));

    static const char *const zip_pn[] = { "strict" };
    static const uint8_t zip_kwd[] = { 1 };
    static const rt_sig zip_sig = { 0, 1, 1, 0, zip_kwd, NULL, NULL };
    rt_dict_set(d, cstr_val("zip"), rt_val_func(rt_func_new_sig(ev_bi_zip_impl, "zip", 0, 0, NULL, zip_pn, &zip_sig)));

    /* Plain builtins */
    rt_dict_set(d, cstr_val("len"), rt_val_func(rt_func_new(ev_bi_len, "len", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("abs"), rt_val_func(rt_func_new(ev_bi_abs, "abs", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("repr"), rt_val_func(rt_func_new(ev_bi_repr, "repr", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("ord"), rt_val_func(rt_func_new(ev_bi_ord, "ord", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("chr"), rt_val_func(rt_func_new(ev_bi_chr, "chr", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("isinstance"), rt_val_func(rt_func_new(ev_bi_isinstance, "isinstance", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("issubclass"), rt_val_func(rt_func_new(ev_bi_issubclass, "issubclass", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("hasattr"), rt_val_func(rt_func_new(ev_bi_hasattr, "hasattr", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("getattr"), rt_val_func(rt_func_new(ev_bi_getattr, "getattr", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("setattr"), rt_val_func(rt_func_new(ev_bi_setattr, "setattr", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("delattr"), rt_val_func(rt_func_new(ev_bi_delattr, "delattr", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("sum"), rt_val_func(rt_func_new(ev_bi_sum, "sum", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("any"), rt_val_func(rt_func_new(ev_bi_any, "any", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("all"), rt_val_func(rt_func_new(ev_bi_all, "all", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("iter"), rt_val_func(rt_func_new(ev_bi_iter, "iter", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("next"), rt_val_func(rt_func_new(ev_bi_next, "next", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("aiter"), rt_val_func(rt_func_new(ev_bi_aiter, "aiter", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("anext"), rt_val_func(rt_func_new(ev_bi_anext, "anext", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("reversed"), rt_val_func(rt_func_new(ev_bi_reversed, "reversed", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("map"), rt_val_func(rt_func_new(ev_bi_map, "map", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("filter"), rt_val_func(rt_func_new(ev_bi_filter, "filter", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("format"), rt_val_func(rt_func_new(ev_bi_format, "format", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("vars"), rt_val_func(rt_func_new(ev_bi_vars, "vars", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("globals"), rt_val_func(rt_func_new(ev_bi_globals, "globals", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("locals"), rt_val_func(rt_func_new(ev_bi_locals, "locals", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("super"), rt_val_func(rt_func_new(ev_bi_super, "super", -1, 0, NULL)));

    /* F3 builtins */
    rt_dict_set(d, cstr_val("callable"), rt_val_func(rt_func_new(rt_f3_callable, "callable", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("hash"), rt_val_func(rt_func_new(rt_f3_hash, "hash", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("id"), rt_val_func(rt_func_new(rt_f3_id, "id", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("divmod"), rt_val_func(rt_func_new(rt_f3_divmod, "divmod", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("pow"), rt_val_func(rt_func_new(rt_f3_pow, "pow", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("round"), rt_val_func(rt_func_new(rt_f3_round, "round", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("bin"), rt_val_func(rt_func_new(rt_f3_bin, "bin", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("oct"), rt_val_func(rt_func_new(rt_f3_oct, "oct", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("hex"), rt_val_func(rt_func_new(rt_f3_hex, "hex", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("ascii"), rt_val_func(rt_func_new(rt_f3_ascii, "ascii", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("dir"), rt_val_func(rt_func_new(rt_f3_dir, "dir", -1, 0, NULL)));
    rt_dict_set(d, cstr_val("input"), rt_val_func(rt_func_new(rt_f3_input, "input", -1, 0, NULL)));

    /* Dynamic evaluation builtins (recursive eval/exec/compile) */
    rt_dict_set(d, cstr_val("eval"), rt_eval_fn_val());
    rt_dict_set(d, cstr_val("exec"), rt_exec_fn_val());
    rt_dict_set(d, cstr_val("compile"), rt_compile_fn_val());
    rt_dict_set(d, cstr_val("__import__"), rt_builtin_import_val());
    if (rt_io_open_val_hook) rt_dict_set(d, cstr_val("open"), rt_io_open_val_hook());

    /* Builtin types */
    rt_dict_set(d, cstr_val("int"), rt_val_class(&rt_type_int));
    rt_dict_set(d, cstr_val("float"), rt_val_class(&rt_type_float));
    rt_dict_set(d, cstr_val("bool"), rt_val_class(&rt_type_bool));
    rt_dict_set(d, cstr_val("str"), rt_val_class(&rt_type_str));
    rt_dict_set(d, cstr_val("list"), rt_val_class(&rt_type_list));
    rt_dict_set(d, cstr_val("dict"), rt_val_class(&rt_type_dict));
    rt_dict_set(d, cstr_val("tuple"), rt_val_class(&rt_type_tuple));
    rt_dict_set(d, cstr_val("set"), rt_val_class(&rt_type_set));
    rt_dict_set(d, cstr_val("frozenset"), rt_val_class(&rt_type_frozenset));
    rt_dict_set(d, cstr_val("range"), rt_val_class(&rt_type_range));
    rt_dict_set(d, cstr_val("frozendict"), rt_val_class(&rt_type_frozendict));
    rt_dict_set(d, cstr_val("type"), rt_val_class(&rt_type_type));
    rt_dict_set(d, cstr_val("object"), rt_val_class(&rt_type_object));
    rt_dict_set(d, cstr_val("property"), rt_val_class(&rt_type_property));
    rt_dict_set(d, cstr_val("classmethod"), rt_val_class(&rt_type_classmethod));
    rt_dict_set(d, cstr_val("staticmethod"), rt_val_class(&rt_type_staticmethod));
    rt_dict_set(d, cstr_val("complex"), rt_val_class(&rt_type_complex));
    rt_dict_set(d, cstr_val("slice"), rt_val_class(&rt_type_slice));
    rt_dict_set(d, cstr_val("sentinel"), rt_val_class(&rt_type_sentinel));
    rt_dict_set(d, cstr_val("bytes"), rt_val_class(&rt_type_bytes));
    rt_dict_set(d, cstr_val("bytearray"), rt_val_class(&rt_type_bytearray));
    rt_dict_set(d, cstr_val("memoryview"), rt_val_class(&rt_type_memoryview));

    /* Builtin exceptions */
    rt_dict_set(d, cstr_val("BaseException"), rt_val_class(&rt_exc_BaseException));
#define EV_BI_EXC(name, base) rt_dict_set(d, cstr_val(#name), rt_val_class(&rt_exc_##name));
    RT_EXC_LIST(EV_BI_EXC)
#undef EV_BI_EXC
    rt_dict_set(d, cstr_val("IOError"), rt_val_class(&rt_exc_OSError));
    rt_dict_set(d, cstr_val("EnvironmentError"), rt_val_class(&rt_exc_OSError));

    /* Singletons */
    rt_dict_set(d, cstr_val("Ellipsis"), rt_ellipsis());
    rt_dict_set(d, cstr_val("NotImplemented"), rt_not_implemented());
    rt_dict_set(d, cstr_val("True"), rt_val_bool(true));
    rt_dict_set(d, cstr_val("False"), rt_val_bool(false));
    rt_dict_set(d, cstr_val("None"), rt_val_none());
    rt_dict_set(d, cstr_val("__debug__"), rt_val_bool(true));

    for (int64_t i = 0; i < d->nent; i++) {
        if (!rt_val_is_dummy(d->ent[i].key) && rt_val_is_func(d->ent[i].value))
            rt_val_func_ptr(d->ent[i].value)->has_env |= RT_FUNC_NOBIND;
    }

    ev_builtins_cache = bv;
    RT_ATOMIC_STORE_REL(&ev_builtins_inited, 1u);
    if (mt) rt_lock_release(&ev_init_lock);
    return bv;
}

/* ---- Namespace lookup / store / delete ---- */

static bool ev_mapping_try_get_nm(rt_val map, const rt_name *nm, rt_val *out)
{
    if (rt_val_is_dict(map)) {
        return dict_lookup_name(rt_val_dict_ptr(map), nm, out);
    }
    if (rt_val_is_obj(map)) {
        return rt_cls_ns_try(map, nm->s.p, out);
    }
    return false;
}

static bool ev_global_try_get_nm(EvFrame *F, const rt_name *nm, rt_val *out)
{
    if (rt_val_is_none(F->globals)) {
        if (rt_globals_has(nm->s)) {
            *out = rt_globals_get(nm->s);
            return true;
        }
        if (nm == ev_nm_name) { *out = cstr_val("__main__"); return true; }
        if (nm == ev_nm_package) { *out = rt_val_none(); return true; }
        if (nm == ev_nm_spec) { *out = rt_val_none(); return true; }
        return false;
    }
    return ev_mapping_try_get_nm(F->globals, nm, out);
}

static bool ev_builtin_try_get_nm(EvFrame *F, const rt_name *nm, rt_val *out)
{
    rt_val b = F->builtins;
    if (rt_val_is_dict(F->globals)) {
        rt_val gb;
        if (dict_lookup_name(rt_val_dict_ptr(F->globals), ev_nm_builtins, &gb)) {
            b = gb;
        }
    }
    if (rt_val_is_dict(b)) {
        return dict_lookup_name(rt_val_dict_ptr(b), nm, out);
    }
    if (rt_val_is_obj(b)) {
        if (rt_val_hasattr(b, nm)) {
            *out = rt_val_getattr(b, nm);
            return true;
        }
        return false;
    }
    return false;
}

static rt_val ev_load_name(EvFrame *F, EvNode *n)
{
    const char *id = n->u.name.id;
    switch (n->u.name.var_kind) {
    case EV_VAR_LOCAL: {
        rt_val v = F->slots[n->u.name.slot];
        if (rt_val_is_dummy(v)) {
            rt_fail_fmt("UnboundLocalError", "cannot access local variable '%s' where it is not associated with a value", id);
        }
        return v;
    }
    case EV_VAR_CELL:
        return rt_cell_get(F->slots[n->u.name.slot], id, 0);
    case EV_VAR_FREE:
        return rt_cell_get(F->frees[n->u.name.slot], id, 1);
    case EV_VAR_GLOBAL: {
        const rt_name *nm = n->u.name.nm ? n->u.name.nm : rt_name_c(id);
        rt_val out;
        if (ev_global_try_get_nm(F, nm, &out)) return out;
        if (ev_builtin_try_get_nm(F, nm, &out)) return out;
        rt_fail_fmt("NameError", "name '%s' is not defined", id);
    }
    case EV_VAR_CLASS_NAME:
    default: {
        const rt_name *nm = n->u.name.nm ? n->u.name.nm : rt_name_c(id);
        rt_val out;
        if (!rt_val_is_none(F->locals) && ev_mapping_try_get_nm(F->locals, nm, &out)) return out;
        if (F->scope->kind == EV_SCOPE_CLASS && n->u.name.slot >= 0) {
            /* Freevar captured from enclosing function scope */
            return rt_cell_get(F->frees[n->u.name.slot], id, 1);
        }
        if (ev_global_try_get_nm(F, nm, &out)) return out;
        if (ev_builtin_try_get_nm(F, nm, &out)) return out;
        rt_fail_fmt("NameError", "name '%s' is not defined", id);
    }
    }
}

static void ev_store_name(EvFrame *F, EvNode *n, rt_val val)
{
    const char *id = n->u.name.id;
    switch (n->u.name.var_kind) {
    case EV_VAR_LOCAL:
        F->slots[n->u.name.slot] = val;
        return;
    case EV_VAR_CELL:
        (void)rt_cell_set(F->slots[n->u.name.slot], val);
        return;
    case EV_VAR_FREE:
        (void)rt_cell_set(F->frees[n->u.name.slot], val);
        return;
    case EV_VAR_GLOBAL: {
        const rt_name *nm = n->u.name.nm ? n->u.name.nm : rt_name_c(id);
        if (rt_val_is_none(F->globals)) {
            rt_globals_set(nm->s, val);
        } else if (rt_val_is_dict(F->globals)) {
            dict_set_name(rt_val_dict_ptr(F->globals), nm, val);
        } else {
            rt_val_setitem(F->globals, rt_val_str_ptr_val(&nm->s), val);
        }
        return;
    }
    case EV_VAR_CLASS_NAME:
    default: {
        const rt_name *nm = n->u.name.nm ? n->u.name.nm : rt_name_c(id);
        if (!rt_val_is_none(F->locals)) {
            if (rt_val_is_dict(F->locals)) dict_set_name(rt_val_dict_ptr(F->locals), nm, val);
            else rt_val_setitem(F->locals, rt_val_str_ptr_val(&nm->s), val);
        } else if (rt_val_is_none(F->globals)) {
            rt_globals_set(nm->s, val);
        } else if (rt_val_is_dict(F->globals)) {
            dict_set_name(rt_val_dict_ptr(F->globals), nm, val);
        } else {
            rt_val_setitem(F->globals, rt_val_str_ptr_val(&nm->s), val);
        }
        return;
    }
    }
}

static void ev_del_name(EvFrame *F, EvNode *n)
{
    const char *id = n->u.name.id;
    switch (n->u.name.var_kind) {
    case EV_VAR_LOCAL:
        if (rt_val_is_dummy(F->slots[n->u.name.slot])) {
            rt_fail_fmt("UnboundLocalError", "cannot access local variable '%s' where it is not associated with a value", id);
        }
        F->slots[n->u.name.slot] = ev_val_dummy();
        return;
    case EV_VAR_CELL:
        (void)rt_cell_del(F->slots[n->u.name.slot], id, 0);
        return;
    case EV_VAR_FREE:
        (void)rt_cell_del(F->frees[n->u.name.slot], id, 1);
        return;
    case EV_VAR_GLOBAL: {
        const rt_name *nm = n->u.name.nm ? n->u.name.nm : rt_name_c(id);
        if (rt_val_is_none(F->globals)) {
            if (!rt_globals_has(nm->s)) rt_fail_fmt("NameError", "name '%s' is not defined", id);
            rt_globals_del(nm->s);
        } else if (rt_val_is_dict(F->globals)) {
            if (!dict_delete_name(rt_val_dict_ptr(F->globals), nm)) {
                rt_fail_fmt("NameError", "name '%s' is not defined", id);
            }
        } else {
            rt_val_delitem(F->globals, rt_val_str_ptr_val(&nm->s));
        }
        return;
    }
    case EV_VAR_CLASS_NAME:
    default: {
        const rt_name *nm = n->u.name.nm ? n->u.name.nm : rt_name_c(id);
        rt_val target_map = (!rt_val_is_none(F->locals)) ? F->locals : F->globals;
        if (rt_val_is_none(target_map)) {
            if (!rt_globals_has(nm->s)) rt_fail_fmt("NameError", "name '%s' is not defined", id);
            rt_globals_del(nm->s);
        } else if (rt_val_is_dict(target_map)) {
            if (!dict_delete_name(rt_val_dict_ptr(target_map), nm)) {
                rt_fail_fmt("NameError", "name '%s' is not defined", id);
            }
        } else {
            rt_val_delitem(target_map, rt_val_str_ptr_val(&nm->s));
        }
        return;
    }
    }
}

static inline rt_val ev_eval_leaf(EvFrame *F, EvNode *n)
{
    if (n->kind == EV_N_NAME && n->u.name.var_kind == EV_VAR_LOCAL) {
        rt_val v = F->slots[n->u.name.slot];
        if (!rt_val_is_dummy(v)) return v;
    } else if (n->kind == EV_N_CONST) {
        return n->u.constant;
    }
    return ev_eval_expr(F, n);
}

static inline rt_val ev_eval_fast(EvFrame *F, EvNode *n)
{
    if (n->kind == EV_N_NAME && n->u.name.var_kind == EV_VAR_LOCAL) {
        rt_val v = F->slots[n->u.name.slot];
        if (!rt_val_is_dummy(v)) return v;
    } else if (n->kind == EV_N_CONST) {
        return n->u.constant;
    } else if (n->kind == EV_N_BINOP) {
        EvOp op = n->u.op.op;
        if (op == EV_OP_ADD || op == EV_OP_SUB || op == EV_OP_MUL) {
            rt_val a = ev_eval_leaf(F, n->u.op.a);
            rt_val b = ev_eval_leaf(F, n->u.op.b);
            if (op == EV_OP_ADD) return rt_vadd(a, b);
            if (op == EV_OP_SUB) return rt_vsub(a, b);
            return rt_vmul(a, b);
        }
    }
    return ev_eval_expr(F, n);
}

/* ---- Assignment & deletion targets ---- */

static rt_val ev_eval_slice_obj(EvFrame *F, EvNode *sl)
{
    rt_val lo = sl->u.slice.lower ? ev_eval_expr(F, sl->u.slice.lower) : rt_val_none();
    rt_val up = sl->u.slice.upper ? ev_eval_expr(F, sl->u.slice.upper) : rt_val_none();
    rt_val st = sl->u.slice.step ? ev_eval_expr(F, sl->u.slice.step) : rt_val_none();
    rt_val args[3] = { lo, up, st };
    return rt_val_call(rt_val_class(&rt_type_slice), args, 3);
}

static rt_val ev_eval_index(EvFrame *F, EvNode *idx)
{
    if (idx->kind == EV_N_SLICE) return ev_eval_slice_obj(F, idx);
    if (idx->kind == EV_N_TUPLE) {
        int len = idx->u.seq.len;
        rt_tuple *t = rt_tuple_new_exact(len);
        size_t bsz = sizeof(rt_tuple) + (size_t)len * sizeof(rt_val);
        for (int i = 0; i < len; i++) {
            rt_val v = ev_eval_index(F, idx->u.seq.items[i]);
            t->items[i] = v;
            rt_gc_wb_buf_val(t, bsz, &t->items[i], v);
        }
        return rt_val_tuple(t);
    }
    return ev_eval_expr(F, idx);
}

static void ev_assign_target(EvFrame *F, EvNode *t, rt_val val)
{
    switch (t->kind) {
    case EV_N_NAME:
        if (t->u.name.var_kind == EV_VAR_LOCAL) {
            F->slots[t->u.name.slot] = val;
            return;
        }
        ev_store_name(F, t, val);
        return;
    case EV_N_ATTR: {
        rt_val obj = ev_eval_fast(F, t->u.attr.obj);
        rt_val_setattr(obj, t->u.attr.nm ? t->u.attr.nm : rt_name_c(t->u.attr.attr), val);
        return;
    }
    case EV_N_SUBSCRIPT: {
        rt_val obj = ev_eval_fast(F, t->u.sub.obj);
        if (t->u.sub.idx->kind == EV_N_SLICE) {
            EvNode *sl = t->u.sub.idx;
            rt_val lo = sl->u.slice.lower ? ev_eval_expr(F, sl->u.slice.lower) : rt_val_none();
            rt_val up = sl->u.slice.upper ? ev_eval_expr(F, sl->u.slice.upper) : rt_val_none();
            rt_val st = sl->u.slice.step ? ev_eval_expr(F, sl->u.slice.step) : rt_val_none();
            rt_val_setslice(obj, lo, up, st, val);
        } else {
            rt_val idx = ev_eval_index(F, t->u.sub.idx);
            rt_val_setitem(obj, idx, val);
        }
        return;
    }
    case EV_N_TUPLE:
    case EV_N_LIST: {
        int n = t->u.seq.len;
        int star = t->u.seq.star_pos - 1;
        if (star < 0 && rt_val_is_tuple(val)) {
            const rt_tuple *tup = rt_val_tuple_ptr(val);
            if (tup->len == n) {
                const rt_val *src = tup->items;
                rt_val *slots = F->slots;
                const int *ls = t->u.seq.local_slots;
                if (ls) {
                    for (int i = 0; i < n; i++) slots[ls[i]] = src[i];
                    return;
                }
                EvNode **items = t->u.seq.items;
                for (int i = 0; i < n; i++) {
                    EvNode *it = items[i];
                    if (it->kind == EV_N_NAME && it->u.name.var_kind == EV_VAR_LOCAL) {
                        slots[it->u.name.slot] = src[i];
                    } else {
                        ev_assign_target(F, it, src[i]);
                    }
                }
                return;
            }
        }
        rt_list *unpacked = rt_unpack(val, n, star);
        for (int i = 0; i < n; i++) {
            EvNode *it = t->u.seq.items[i];
            if (it->kind == EV_N_STARRED) it = it->u.op.a;
            ev_assign_target(F, it, rt_list_item(unpacked, i));
        }
        return;
    }
    default:
        rt_fail("SyntaxError", "cannot assign to expression");
    }
}

static void ev_del_target(EvFrame *F, EvNode *t)
{
    switch (t->kind) {
    case EV_N_NAME:
        ev_del_name(F, t);
        return;
    case EV_N_ATTR: {
        rt_val obj = ev_eval_expr(F, t->u.attr.obj);
        rt_val_delattr(obj, t->u.attr.nm ? t->u.attr.nm : rt_name_c(t->u.attr.attr));
        return;
    }
    case EV_N_SUBSCRIPT: {
        rt_val obj = ev_eval_expr(F, t->u.sub.obj);
        if (t->u.sub.idx->kind == EV_N_SLICE) {
            EvNode *sl = t->u.sub.idx;
            rt_val lo = sl->u.slice.lower ? ev_eval_expr(F, sl->u.slice.lower) : rt_val_none();
            rt_val up = sl->u.slice.upper ? ev_eval_expr(F, sl->u.slice.upper) : rt_val_none();
            rt_val st = sl->u.slice.step ? ev_eval_expr(F, sl->u.slice.step) : rt_val_none();
            rt_val_delslice(obj, lo, up, st);
        } else {
            rt_val idx = ev_eval_index(F, t->u.sub.idx);
            rt_val_delitem(obj, idx);
        }
        return;
    }
    case EV_N_TUPLE:
    case EV_N_LIST:
        for (int i = 0; i < t->u.seq.len; i++) ev_del_target(F, t->u.seq.items[i]);
        return;
    default:
        rt_fail("SyntaxError", "cannot delete expression");
    }
}

/* ---- Operators ---- */

static inline rt_val ev_apply_binop(EvOp op, rt_val a, rt_val b)
{
    switch (op) {
    case EV_OP_ADD:      return rt_vadd(a, b);
    case EV_OP_SUB:      return rt_vsub(a, b);
    case EV_OP_MUL:      return rt_vmul(a, b);
    case EV_OP_DIV:      return rt_val_truediv(a, b);
    case EV_OP_FLOORDIV: return rt_vfloordiv(a, b);
    case EV_OP_MOD:      return rt_vmod(a, b);
    case EV_OP_POW:      return rt_val_pow(a, b);
    case EV_OP_LSHIFT:   return rt_val_shl(a, b);
    case EV_OP_RSHIFT:   return rt_val_shr(a, b);
    case EV_OP_BITAND:   return rt_vand(a, b);
    case EV_OP_BITOR:    return rt_vor(a, b);
    case EV_OP_BITXOR:   return rt_vxor(a, b);
    case EV_OP_MATMUL:   return rt_val_matmul(a, b);
    default:             rt_fail("RuntimeError", "unknown binary operator");
    }
}

static const char *ev_iop_dunder(EvOp op)
{
    switch (op) {
    case EV_OP_ADD:      return "__iadd__";
    case EV_OP_SUB:      return "__isub__";
    case EV_OP_MUL:      return "__imul__";
    case EV_OP_DIV:      return "__itruediv__";
    case EV_OP_FLOORDIV: return "__ifloordiv__";
    case EV_OP_MOD:      return "__imod__";
    case EV_OP_POW:      return "__ipow__";
    case EV_OP_LSHIFT:   return "__ilshift__";
    case EV_OP_RSHIFT:   return "__irshift__";
    case EV_OP_BITAND:   return "__iand__";
    case EV_OP_BITOR:    return "__ior__";
    case EV_OP_BITXOR:   return "__ixor__";
    case EV_OP_MATMUL:   return "__imatmul__";
    default:             return NULL;
    }
}

static rt_val ev_apply_augop(EvOp op, rt_val lhs, rt_val rhs)
{
    if (rt_val_is_list(lhs) && op == EV_OP_ADD) {
        rt_list_extend(rt_val_list_ptr(lhs), rhs);
        return lhs;
    }
    if (rt_val_is_list(lhs) && op == EV_OP_MUL) {
        rt_list *r = rt_list_repeat(rt_val_list_ptr(lhs), rt_val_count(rhs));
        rt_val_list_ptr(lhs)->len = 0;
        rt_list_extend(rt_val_list_ptr(lhs), rt_val_list(r));
        return lhs;
    }
    if (rt_val_is_dict(lhs) && op == EV_OP_BITOR) {
        return rt_val_dict_ior(lhs, rhs);
    }
    if (rt_val_is_obj(lhs)) {
        const char *im = ev_iop_dunder(op);
        rt_val out;
        if (im && rt_obj_special(lhs, im, &rhs, 1, &out) && !rt_is_not_impl_obj(out)) {
            return out;
        }
    }
    rt_aug_set(lhs, rhs);
    rt_val res;
    switch (op) {
    case EV_OP_BITOR:  res = rt_val_ior(lhs, rhs); break;
    case EV_OP_BITAND: res = rt_val_iand(lhs, rhs); break;
    case EV_OP_SUB:    res = rt_val_isub(lhs, rhs); break;
    case EV_OP_BITXOR: res = rt_val_ixor(lhs, rhs); break;
    case EV_OP_MATMUL: res = rt_val_imatmul(lhs, rhs); break;
    case EV_OP_ADD:    res = rt_vappend(lhs, rhs); break;
    default:           res = ev_apply_binop(op, lhs, rhs); break;
    }
    rt_aug_clear();
    return res;
}

static inline rt_val ev_apply_cmp(EvOp op, rt_val a, rt_val b)
{
    switch (op) {
    case EV_OP_EQ:    return rt_val_both_int(a, b) ? rt_val_bool(a.bits == b.bits) : rt_val_richcmp(RT_PYCMP_EQ, a, b);
    case EV_OP_NE:    return rt_val_both_int(a, b) ? rt_val_bool(a.bits != b.bits) : rt_val_richcmp(RT_PYCMP_NE, a, b);
    case EV_OP_LT:    return rt_val_both_int(a, b) ? rt_val_bool(rt_val_i48(a) < rt_val_i48(b)) : rt_val_richcmp(RT_PYCMP_LT, a, b);
    case EV_OP_LE:    return rt_val_both_int(a, b) ? rt_val_bool(rt_val_i48(a) <= rt_val_i48(b)) : rt_val_richcmp(RT_PYCMP_LE, a, b);
    case EV_OP_GT:    return rt_val_both_int(a, b) ? rt_val_bool(rt_val_i48(a) > rt_val_i48(b)) : rt_val_richcmp(RT_PYCMP_GT, a, b);
    case EV_OP_GE:    return rt_val_both_int(a, b) ? rt_val_bool(rt_val_i48(a) >= rt_val_i48(b)) : rt_val_richcmp(RT_PYCMP_GE, a, b);
    case EV_OP_IN:    return rt_val_bool(rt_val_contains(b, a));
    case EV_OP_NOTIN: return rt_val_bool(!rt_val_contains(b, a));
    case EV_OP_IS:    return rt_val_bool(rt_val_is(a, b));
    case EV_OP_ISNOT: return rt_val_bool(!rt_val_is(a, b));
    default:          return rt_val_bool(false);
    }
}

/* ---- Call evaluation ---- */

static rt_val ev_eval_call(EvFrame *F, rt_val callee, EvCallArg *args, int nargs)
{
    int needs_ex = 0;
    for (int i = 0; i < nargs; i++) {
        if (args[i].kw || args[i].is_star || args[i].is_dblstar) { needs_ex = 1; break; }
    }
    if (!needs_ex) {
        if (nargs == 0) return rt_val_call(callee, NULL, 0);
        if (nargs <= 16) {
            rt_val svals[16];
            for (int i = 0; i < nargs; i++) svals[i] = ev_eval_fast(F, args[i].val);
            return rt_val_call(callee, svals, nargs);
        }
        rt_val *vals = (rt_val *)rt_alloc((size_t)nargs * sizeof(rt_val));
        for (int i = 0; i < nargs; i++) vals[i] = ev_eval_fast(F, args[i].val);
        return rt_val_call(callee, vals, nargs);
    }
    rt_list *pos = rt_list_new();
    rt_dict *kw = NULL;
    for (int i = 0; i < nargs; i++) {
        if (args[i].kw) {
            if (!kw) kw = rt_dict_new();
            rt_val v = ev_eval_expr(F, args[i].val);
            rt_kwargs_set_c(kw, args[i].kw, v, callee);
        } else if (args[i].is_dblstar) {
            if (!kw) kw = rt_dict_new();
            rt_val v = ev_eval_expr(F, args[i].val);
            rt_kwargs_merge(kw, v, callee);
        } else if (args[i].is_star) {
            rt_val v = ev_eval_expr(F, args[i].val);
            rt_star_extend(pos, v);
        } else {
            rt_val v = ev_eval_expr(F, args[i].val);
            rt_list_append(pos, v);
        }
    }
    return rt_call_ex(callee, pos, kw);
}

/* ---- Functions & Closures -> Real Canopy rt_func ---- */

static rt_val ev_spawn_gen(EvNode *fn, EvScope *sc, rt_val globals, rt_val builtins,
                           rt_val *free_cells, rt_val *init_args, int64_t ninit_args);

static rt_val ev_func_exec(EvFuncEnv *fenv, rt_val *args, int64_t nargs, rt_val *slots, int stack_budget_inc)
{
    EvScope *sc = fenv->scope;
    rt_enter();

    EvFrame frame;
    frame.scope = sc;
    frame.globals = fenv->globals;
    frame.locals = rt_val_none();
    frame.builtins = fenv->builtins;
    frame.slots = slots;
    frame.frees = fenv->free_cells;
    frame.mode = EV_MODE_EXEC;
    frame.prev = ev_cur_frame;

    int nlocals = sc->nlocals;
    if (nlocals > 0) {
        int nbound = (int)(nargs - 1);
        if (nbound > nlocals) nbound = nlocals;
        if (!sc->has_cells) {
            for (int i = 0; i < nbound; i++) slots[i] = args[i + 1];
            rt_val dummy = ev_val_dummy();
            for (int i = nbound; i < nlocals; i++) slots[i] = dummy;
        } else {
            for (int i = 0; i < nlocals; i++) {
                slots[i] = sc->is_cell[i] ? rt_cell_new() : ev_val_dummy();
            }
            for (int i = 0; i < nbound; i++) {
                if (sc->is_cell[i]) (void)rt_cell_set(slots[i], args[i + 1]);
                else slots[i] = args[i + 1];
            }
        }
    }

    EvFrame *volatile saved_frame = ev_cur_frame;
    volatile int budget_dec = stack_budget_inc;
    ev_cur_frame = &frame;

    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        rt_val ret;
        if (fenv->func_node->u.func.is_lambda) {
            ret = ev_eval_fast(&frame, fenv->func_node->u.func.body);
        } else {
            EvRes r = ev_exec_suite(&frame, fenv->func_node->u.func.body);
            ret = (r.flow == EV_FLOW_RETURN) ? r.val : rt_val_none();
        }
        rt_try_pop(&t);
        ev_cur_frame = saved_frame;
        ev_stack_slots_used -= budget_dec;
        rt_leave();
        return ret;
    } else {
        rt_val exc = rt_try_caught(&t);
        ev_cur_frame = saved_frame;
        ev_stack_slots_used -= budget_dec;
        rt_leave();
        rt_raise_again(exc);
    }
}

static rt_val ev_func_trampoline(rt_val *args, int64_t nargs)
{
    EvFuncEnv *fenv = (EvFuncEnv *)rt_val_obj_ptr(args[0]);
    EvScope *sc = fenv->scope;

    if (sc->is_gen || sc->is_async) {
        return ev_spawn_gen(fenv->func_node, sc, fenv->globals, fenv->builtins,
                            fenv->free_cells, args + 1, nargs - 1);
    }

    int nlocals = sc->nlocals;
    if (nlocals == 0) {
        return ev_func_exec(fenv, args, nargs, NULL, 0);
    }
    if (nlocals <= 32) {
        rt_val sbuf[32];
        return ev_func_exec(fenv, args, nargs, sbuf, 0);
    }
    if (nlocals <= 128 && ev_stack_slots_used + 128 <= 4096) {
        rt_val sbuf[128];
        ev_stack_slots_used += 128;
        return ev_func_exec(fenv, args, nargs, sbuf, 128);
    }
    if (nlocals <= 512 && ev_stack_slots_used + 512 <= 4096) {
        rt_val sbuf[512];
        ev_stack_slots_used += 512;
        return ev_func_exec(fenv, args, nargs, sbuf, 512);
    }
    if (nlocals <= 2048 && ev_stack_slots_used + 2048 <= 4096) {
        rt_val sbuf[2048];
        ev_stack_slots_used += 2048;
        return ev_func_exec(fenv, args, nargs, sbuf, 2048);
    }
    if (nlocals <= 4096 && ev_stack_slots_used + 4096 <= 4096) {
        rt_val sbuf[4096];
        ev_stack_slots_used += 4096;
        return ev_func_exec(fenv, args, nargs, sbuf, 4096);
    }
    rt_val *slots = (rt_val *)rt_alloc((size_t)nlocals * sizeof(rt_val));
    return ev_func_exec(fenv, args, nargs, slots, 0);
}

static rt_val ev_make_func(EvFrame *F, EvNode *fn)
{
    EvParams *ps = &fn->u.func.params;
    EvScope *sc = fn->u.func.scope;

    /* Evaluate positional and keyword-only defaults at function creation time */
    int npos_dflt = 0;
    for (int i = 0; i < ps->len; i++) {
        if ((ps->items[i].kind == 0 || ps->items[i].kind == 1) && ps->items[i].dflt) npos_dflt++;
    }
    rt_val *pos_dflts = npos_dflt > 0 ? (rt_val *)rt_alloc_kind((size_t)npos_dflt * sizeof(rt_val), RT_GCK_VALS) : NULL;
    int pi = 0;
    for (int i = 0; i < ps->len; i++) {
        if ((ps->items[i].kind == 0 || ps->items[i].kind == 1) && ps->items[i].dflt) {
            rt_val dv = ev_eval_expr(F, ps->items[i].dflt);
            pos_dflts[pi] = dv;
            rt_gc_wb_val(&pos_dflts[pi], dv);
            pi++;
        }
    }

    int nnamed = ps->npos + ps->nkwonly;
    static const char *const ev_empty_pnames[1] = { NULL };
    const char **pnames = nnamed > 0 ? (const char **)rt_alloc_kind((size_t)nnamed * sizeof(const char *), RT_GCK_PTRS) : NULL;
    const char *const *pnames_arg = pnames ? (const char *const *)pnames : (ps->varkw_idx >= 0 ? ev_empty_pnames : NULL);
    int ni = 0;
    for (int i = 0; i < ps->len; i++) {
        if (ps->items[i].kind == 0 || ps->items[i].kind == 1) pnames[ni++] = ps->items[i].name;
    }
    for (int i = 0; i < ps->len; i++) {
        if (ps->items[i].kind == 3) pnames[ni++] = ps->items[i].name;
    }

    int need_sig = (ps->nposonly > 0 || ps->nkwonly > 0 || ps->varargs_idx >= 0 || ps->varkw_idx >= 0);
    rt_sig *sig = NULL;
    if (need_sig) {
        sig = (rt_sig *)rt_alloc_kind(sizeof *sig, RT_GCK_IMMUTABLE);
        sig->nposonly = ps->nposonly;
        sig->nkwonly = ps->nkwonly;
        sig->varargs = (ps->varargs_idx >= 0) ? 1 : 0;
        sig->varkw = (ps->varkw_idx >= 0) ? 1 : 0;
        if (ps->nkwonly > 0) {
            uint8_t *kwhas = (uint8_t *)rt_alloc_atomic((size_t)ps->nkwonly);
            rt_val *kwvals = (rt_val *)rt_alloc_kind((size_t)ps->nkwonly * sizeof(rt_val), RT_GCK_VALS);
            int ki = 0;
            for (int i = 0; i < ps->len; i++) {
                if (ps->items[i].kind == 3) {
                    if (ps->items[i].dflt) {
                        kwhas[ki] = 2;
                        rt_val kv = ev_eval_expr(F, ps->items[i].dflt);
                        kwvals[ki] = kv;
                        rt_gc_wb_val(&kwvals[ki], kv);
                    } else {
                        kwhas[ki] = 0;
                        kwvals[ki] = ev_val_dummy();
                    }
                    ki++;
                }
            }
            sig->kwhasdef = kwhas;
            sig->kwvals = kwvals;
            rt_gc_wb(sig);
        }
    }

    /* Capture closure cells from enclosing frame */
    rt_class_ready_inline(&ev_func_env_cls);
    EvFuncEnv *fenv = (EvFuncEnv *)rt_alloc_kind(sizeof *fenv, RT_GCK_IMMUTABLE);
    fenv->hdr.cls = &ev_func_env_cls;
    fenv->func_node = fn;
    fenv->scope = sc;
    fenv->globals = F->globals;
    fenv->builtins = F->builtins;
    fenv->nfree = sc->nfrees;
    if (sc->nfrees > 0) {
        fenv->free_cells = (rt_val *)rt_alloc_kind((size_t)sc->nfrees * sizeof(rt_val), RT_GCK_VALS);
        for (int i = 0; i < sc->nfrees; i++) {
            EvFreeSpec fs = sc->frees[i];
            fenv->free_cells[i] = fs.from_free ? F->frees[fs.parent_idx] : F->slots[fs.parent_idx];
        }
        rt_gc_wb(fenv);
    }

    rt_func *f = sig
        ? rt_func_new_sig(ev_func_trampoline, sc->qualname, ps->npos, npos_dflt, pos_dflts, pnames_arg, sig)
        : rt_func_new_pn(ev_func_trampoline, sc->qualname, ps->npos, npos_dflt, pos_dflts, pnames_arg);
    f->env = rt_val_obj(&fenv->hdr);
    f->has_env = 1;
    if (fn->u.func.is_async) f->co_flags |= 0x80;
    return rt_val_func(f);
}

/* ---- Comprehension evaluation & structural pattern matching ---- */

static void ev_eval_comp_clause(EvFrame *cf, EvNode *n, int cidx, rt_val first_iter_val, rt_val accum)
{
    EvCompClause *cl = &n->u.comp.clauses[cidx];
    if (cl->is_async) ev_not_impl("async comprehensions require async def");
    rt_val iter_v = (cidx == 0) ? first_iter_val : ev_eval_expr(cf, cl->iter);
    rt_iter it = rt_val_iter(iter_v);
    rt_val item;
    while (rt_iter_next(&it, &item)) {
        ev_assign_target(cf, cl->target, item);
        int ok = 1;
        for (int j = 0; j < cl->nifs; j++) {
            if (!rt_vtruthy(ev_eval_expr(cf, cl->ifs[j]))) { ok = 0; break; }
        }
        if (!ok) continue;
        if (cidx + 1 < n->u.comp.nclauses) {
            ev_eval_comp_clause(cf, n, cidx + 1, first_iter_val, accum);
        } else if (n->kind == EV_N_LISTCOMP) {
            rt_list_append(rt_val_list_ptr(accum), ev_eval_expr(cf, n->u.comp.elt));
        } else if (n->kind == EV_N_SETCOMP) {
            rt_set_add(rt_val_set_ptr(accum), ev_eval_expr(cf, n->u.comp.elt));
        } else if (n->kind == EV_N_DICTCOMP) {
            rt_val k = ev_eval_expr(cf, n->u.comp.elt);
            rt_val v = ev_eval_expr(cf, n->u.comp.val);
            rt_dict_set(rt_val_dict_ptr(accum), k, v);
        }
    }
}

static rt_val ev_eval_comp(EvFrame *F, EvNode *n)
{
    if (n->kind == EV_N_GENEXP) {
        rt_val first_v = ev_eval_expr(F, n->u.comp.clauses[0].iter);
        rt_val it_obj = n->u.comp.clauses[0].is_async ? rt_aiter(first_v) : rt_iter_builtin(first_v, 0, rt_val_none());
        EvNode *gfn = n->u.comp.gen_fn;
        EvScope *gsc = gfn->u.func.scope;
        rt_val *frees = NULL;
        if (gsc->nfrees > 0) {
            frees = (rt_val *)rt_alloc((size_t)gsc->nfrees * sizeof(rt_val));
            for (int i = 0; i < gsc->nfrees; i++) {
                EvFreeSpec fs = gsc->frees[i];
                frees[i] = fs.from_free ? F->frees[fs.parent_idx] : F->slots[fs.parent_idx];
            }
        }
        return ev_spawn_gen(gfn, gsc, F->globals, F->builtins, frees, &it_obj, 1);
    }
    rt_val first_iter_v = ev_eval_expr(F, n->u.comp.clauses[0].iter);
    EvScope *sc = n->u.comp.scope;
    EvFrame cf;
    memset(&cf, 0, sizeof cf);
    cf.scope = sc;
    cf.globals = F->globals;
    cf.locals = (F->scope->kind == EV_SCOPE_MODULE || F->scope->kind == EV_SCOPE_COMP) ? F->locals : rt_val_none();
    cf.builtins = F->builtins;
    cf.mode = EV_MODE_EXEC;
    cf.prev = F;
    rt_val sslots[16];
    rt_val sfrees[16];
    if (sc->nlocals > 0) {
        cf.slots = (sc->nlocals <= 16) ? sslots : (rt_val *)rt_alloc((size_t)sc->nlocals * sizeof(rt_val));
        if (!sc->has_cells) {
            rt_val dummy = ev_val_dummy();
            for (int i = 0; i < sc->nlocals; i++) cf.slots[i] = dummy;
        } else {
            for (int i = 0; i < sc->nlocals; i++) {
                cf.slots[i] = sc->is_cell[i] ? rt_cell_new() : ev_val_dummy();
            }
        }
    }
    if (sc->nfrees > 0) {
        cf.frees = (sc->nfrees <= 16) ? sfrees : (rt_val *)rt_alloc((size_t)sc->nfrees * sizeof(rt_val));
        for (int i = 0; i < sc->nfrees; i++) {
            EvFreeSpec fs = sc->frees[i];
            cf.frees[i] = fs.from_free ? F->frees[fs.parent_idx] : F->slots[fs.parent_idx];
        }
    }
    volatile rt_val accum = (n->kind == EV_N_LISTCOMP) ? rt_val_list(rt_list_new())
                          : (n->kind == EV_N_SETCOMP) ? rt_set_empty(0)
                          : rt_val_dict(rt_dict_new());
    EvFrame *volatile saved = ev_cur_frame;
    ev_cur_frame = &cf;
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        rt_val acc = accum;
        ev_eval_comp_clause(&cf, n, 0, first_iter_v, acc);
        rt_try_pop(&t);
        ev_cur_frame = saved;
        return acc;
    } else {
        rt_val exc = rt_try_caught(&t);
        ev_cur_frame = saved;
        rt_raise_again(exc);
    }
}

typedef struct {
    EvNode *name_node;
    rt_val val;
} EvPatBind;

static void ev_pat_bind_push(EvPatBind **arr, int *len, int *cap, EvNode *nm, rt_val val)
{
    if (*len == *cap) {
        int ncap = *cap ? (*cap * 2) : 8;
        EvPatBind *na = (EvPatBind *)rt_alloc((size_t)ncap * sizeof(EvPatBind));
        if (*len > 0) memcpy(na, *arr, (size_t)(*len) * sizeof(EvPatBind));
        *arr = na;
        *cap = ncap;
    }
    (*arr)[*len].name_node = nm;
    (*arr)[*len].val = val;
    (*len)++;
}

static int ev_is_match_sequence(rt_val v)
{
    if (rt_val_is_list(v) || rt_val_is_tuple(v) || rt_val_is_range(v)) return 1;
    if (rt_val_is_obj(v)) {
        rt_class *c = rt_val_obj_ptr(v)->cls;
        if (rt_class_is_subclass(c, &rt_type_str) || rt_class_is_subclass(c, &rt_type_bytes) ||
            rt_class_is_subclass(c, &rt_type_bytearray) || rt_class_is_subclass(c, &rt_type_dict) ||
            rt_class_is_subclass(c, &rt_type_frozendict) || rt_class_is_subclass(c, &rt_type_set) ||
            rt_class_is_subclass(c, &rt_type_frozenset)) {
            return 0;
        }
        if (rt_class_is_subclass(c, &rt_type_list) || rt_class_is_subclass(c, &rt_type_tuple)) return 1;
        if (rt_val_hasattr(v, rt_name_c("__getitem__")) && rt_val_hasattr(v, rt_name_c("__len__")) &&
            !rt_val_hasattr(v, rt_name_c("keys"))) {
            return 1;
        }
    }
    return 0;
}

static int ev_is_match_mapping(rt_val v)
{
    if (rt_val_is_dict(v)) return 1;
    if (rt_val_is_obj(v)) {
        rt_class *c = rt_val_obj_ptr(v)->cls;
        if (rt_class_is_subclass(c, &rt_type_dict) || rt_class_is_subclass(c, &rt_type_frozendict)) return 1;
        if (rt_val_hasattr(v, rt_name_c("keys")) && rt_val_hasattr(v, rt_name_c("__getitem__"))) return 1;
    }
    return 0;
}

static int ev_is_self_match_class(const rt_class *c)
{
    return c == &rt_type_bool || c == &rt_type_bytearray || c == &rt_type_bytes ||
           c == &rt_type_dict || c == &rt_type_float || c == &rt_type_frozenset ||
           c == &rt_type_int || c == &rt_type_list || c == &rt_type_set ||
           c == &rt_type_str || c == &rt_type_tuple;
}

static int ev_match_pat_rec(EvFrame *F, EvPattern *pat, rt_val subj, EvPatBind **binds, int *nbinds, int *capbinds)
{
    switch (pat->kind) {
    case EV_PAT_WILD:
        return 1;
    case EV_PAT_CAPTURE:
        ev_pat_bind_push(binds, nbinds, capbinds, pat->u.name_node, subj);
        return 1;
    case EV_PAT_SINGLETON:
        return rt_val_is(subj, pat->u.lit) ? 1 : 0;
    case EV_PAT_LITERAL:
        return rt_val_eq(subj, pat->u.lit) ? 1 : 0;
    case EV_PAT_VALUE: {
        rt_val v = ev_eval_expr(F, pat->u.val_expr);
        return rt_val_eq(subj, v) ? 1 : 0;
    }
    case EV_PAT_AS: {
        int saved = *nbinds;
        if (!ev_match_pat_rec(F, pat->u.asp.inner, subj, binds, nbinds, capbinds)) {
            *nbinds = saved;
            return 0;
        }
        ev_pat_bind_push(binds, nbinds, capbinds, pat->u.asp.name_node, subj);
        return 1;
    }
    case EV_PAT_OR: {
        for (int i = 0; i < pat->u.orp.nalts; i++) {
            int saved = *nbinds;
            if (ev_match_pat_rec(F, pat->u.orp.alts[i], subj, binds, nbinds, capbinds)) return 1;
            *nbinds = saved;
        }
        return 0;
    }
    case EV_PAT_SEQ: {
        if (!ev_is_match_sequence(subj)) return 0;
        rt_list *elems = rt_list_new();
        rt_iter it = rt_val_iter(subj);
        rt_val item;
        while (rt_iter_next(&it, &item)) rt_list_append(elems, item);
        int64_t slen = elems->len;
        int np = pat->u.seq.nitems;
        int star = pat->u.seq.star_idx;
        if (star < 0) {
            if (slen != (int64_t)np) return 0;
            int saved = *nbinds;
            for (int i = 0; i < np; i++) {
                if (!ev_match_pat_rec(F, pat->u.seq.items[i], rt_list_item(elems, i), binds, nbinds, capbinds)) {
                    *nbinds = saved;
                    return 0;
                }
            }
            return 1;
        } else {
            if (slen < (int64_t)(np - 1)) return 0;
            int saved = *nbinds;
            for (int i = 0; i < star; i++) {
                if (!ev_match_pat_rec(F, pat->u.seq.items[i], rt_list_item(elems, i), binds, nbinds, capbinds)) {
                    *nbinds = saved;
                    return 0;
                }
            }
            int tail = np - 1 - star;
            int64_t mid_end = slen - (int64_t)tail;
            if (pat->u.seq.star_name) {
                rt_list *ml = rt_list_new();
                for (int64_t k = star; k < mid_end; k++) rt_list_append(ml, rt_list_item(elems, k));
                ev_pat_bind_push(binds, nbinds, capbinds, pat->u.seq.star_name, rt_val_list(ml));
            }
            for (int i = 0; i < tail; i++) {
                if (!ev_match_pat_rec(F, pat->u.seq.items[star + 1 + i], rt_list_item(elems, mid_end + i), binds, nbinds, capbinds)) {
                    *nbinds = saved;
                    return 0;
                }
            }
            return 1;
        }
    }
    case EV_PAT_MAPPING: {
        if (!ev_is_match_mapping(subj)) return 0;
        int saved = *nbinds;
        int np = pat->u.map.npairs;
        rt_val *mkeys = np > 0 ? (rt_val *)rt_alloc((size_t)np * sizeof(rt_val)) : NULL;
        for (int i = 0; i < np; i++) {
            EvPattern *kp = pat->u.map.keys[i];
            rt_val kv = (kp->kind == EV_PAT_VALUE) ? ev_eval_expr(F, kp->u.val_expr) : kp->u.lit;
            for (int j = 0; j < i; j++) {
                if (rt_val_eq(mkeys[j], kv)) {
                    rt_fail("ValueError", "mapping pattern checks duplicate key");
                }
            }
            mkeys[i] = kv;
            rt_val mv;
            if (rt_val_is_dict(subj)) {
                if (!rt_dict_lookup(rt_val_dict_ptr(subj), kv, &mv)) { *nbinds = saved; return 0; }
            } else {
                if (!rt_val_contains(subj, kv)) { *nbinds = saved; return 0; }
                mv = rt_val_getitem(subj, kv);
            }
            if (!ev_match_pat_rec(F, pat->u.map.vals[i], mv, binds, nbinds, capbinds)) {
                *nbinds = saved;
                return 0;
            }
        }
        if (pat->u.map.rest_name) {
            rt_dict *rest = rt_dict_new();
            rt_iter kit = rt_val_iter(subj);
            rt_val k;
            while (rt_iter_next(&kit, &k)) {
                int seen = 0;
                for (int i = 0; i < np; i++) {
                    if (rt_val_eq(k, mkeys[i])) { seen = 1; break; }
                }
                if (!seen) rt_dict_set(rest, k, rt_val_getitem(subj, k));
            }
            ev_pat_bind_push(binds, nbinds, capbinds, pat->u.map.rest_name, rt_val_dict(rest));
        }
        return 1;
    }
    case EV_PAT_CLASS: {
        rt_val clsv = ev_eval_expr(F, pat->u.cls.cls_expr);
        if (!rt_val_is_class(clsv)) {
            rt_fail("TypeError", "called match pattern must be a type");
        }
        if (!rt_f3_isinstance(subj, clsv)) return 0;
        int saved = *nbinds;
        int npos = pat->u.cls.npos;
        if (ev_is_self_match_class(rt_val_class_ptr(clsv))) {
            if (npos > 1) {
                rt_fail_fmt("TypeError", "%s() accepts 1 positional sub-pattern (%d given)", rt_val_class_ptr(clsv)->name, npos);
            }
            if (npos == 1) {
                if (!ev_match_pat_rec(F, pat->u.cls.pos[0], subj, binds, nbinds, capbinds)) {
                    *nbinds = saved;
                    return 0;
                }
            }
        } else if (npos > 0) {
            const rt_name *manm = rt_name_c("__match_args__");
            if (!rt_val_hasattr(clsv, manm)) {
                rt_fail_fmt("TypeError", "%s() accepts 0 positional sub-patterns (%d given)", rt_val_class_ptr(clsv)->name, npos);
            }
            rt_val margs = rt_val_getattr(clsv, manm);
            if (!rt_val_is_tuple(margs)) {
                rt_fail_fmt("TypeError", "%s.__match_args__ must be a tuple (got %s)", rt_val_class_ptr(clsv)->name, tag_name(margs));
            }
            if ((int64_t)npos > rt_val_tuple_ptr(margs)->len) {
                rt_fail_fmt("TypeError", "%s() accepts %lld positional sub-patterns (%d given)", rt_val_class_ptr(clsv)->name, (long long)rt_val_tuple_ptr(margs)->len, npos);
            }
            for (int i = 0; i < npos; i++) {
                rt_val anv = rt_val_tuple_ptr(margs)->items[i];
                if (!rt_val_is_str(anv)) {
                    rt_fail_fmt("TypeError", "__match_args__ elements must be strings (got %s)", tag_name(anv));
                }
                const char *aname = ev_strndup(rt_val_str_ptr(anv)->p, (size_t)rt_val_str_ptr(anv)->len);
                for (int k = 0; k < pat->u.cls.nkw; k++) {
                    if (strcmp(pat->u.cls.kw_names[k], aname) == 0) {
                        rt_fail_fmt("TypeError", "%s() got multiple sub-patterns for attribute '%s'", rt_val_class_ptr(clsv)->name, aname);
                    }
                }
                const rt_name *nm = rt_name_c(aname);
                if (!rt_val_hasattr(subj, nm)) { *nbinds = saved; return 0; }
                rt_val av = rt_val_getattr(subj, nm);
                if (!ev_match_pat_rec(F, pat->u.cls.pos[i], av, binds, nbinds, capbinds)) {
                    *nbinds = saved;
                    return 0;
                }
            }
        }
        for (int k = 0; k < pat->u.cls.nkw; k++) {
            const rt_name *nm = rt_name_c(pat->u.cls.kw_names[k]);
            if (!rt_val_hasattr(subj, nm)) { *nbinds = saved; return 0; }
            rt_val av = rt_val_getattr(subj, nm);
            if (!ev_match_pat_rec(F, pat->u.cls.kw_pats[k], av, binds, nbinds, capbinds)) {
                *nbinds = saved;
                return 0;
            }
        }
        return 1;
    }
    }
    return 0;
}

static int ev_match_pattern(EvFrame *F, EvPattern *pat, rt_val subj)
{
    EvPatBind *binds = NULL;
    int nbinds = 0, capbinds = 0;
    if (!ev_match_pat_rec(F, pat, subj, &binds, &nbinds, &capbinds)) return 0;
    for (int i = 0; i < nbinds; i++) {
        ev_store_name(F, binds[i].name_node, binds[i].val);
    }
    return 1;
}

/* ---- Expression evaluator ---- */

static rt_val ev_eval_expr(EvFrame *F, EvNode *n)
{
    switch (n->kind) {
    case EV_N_CONST:
        return n->u.constant;
    case EV_N_JOINED_STR: {
        EvBuf out;
        ev_buf_init(&out);
        for (int i = 0; i < n->u.fstr.len; i++) {
            EvFStrPart *p = &n->u.fstr.parts[i];
            if (!p->is_expr) {
                ev_buf_puts(&out, p->lit.p, (size_t)p->lit.len);
                continue;
            }
            if (p->debug_prefix) {
                ev_buf_puts(&out, p->debug_prefix, p->debug_len);
            }
            rt_val v = ev_eval_expr(F, p->expr);
            if (p->conv == 's') v = rt_val_str(rt_val_to_str(v));
            else if (p->conv == 'r') v = rt_val_str(rt_val_repr(v));
            else if (p->conv == 'a') v = rt_val_str(rt_val_ascii(v));
            rt_str spec = { "", 0 };
            if (p->spec) {
                rt_val sv = ev_eval_expr(F, p->spec);
                if (!rt_val_is_str(sv)) rt_fail("TypeError", "format spec must be a str");
                spec = *rt_val_str_ptr(sv);
            }
            rt_str fs = (p->conv != 0 && !p->spec) ? *rt_val_str_ptr(v) : rt_val_format(v, spec);
            ev_buf_puts(&out, fs.p, (size_t)fs.len);
        }
        const char *cp = out.len > 0 ? ev_strndup(out.data, out.len) : "";
        return rt_val_str((rt_str){ cp, (int64_t)out.len });
    }
    case EV_N_NAME:
        if (n->u.name.var_kind == EV_VAR_LOCAL) {
            rt_val v = F->slots[n->u.name.slot];
            if (!rt_val_is_dummy(v)) return v;
        }
        return ev_load_name(F, n);
    case EV_N_LIST: {
        rt_list *l = rt_list_new();
        for (int i = 0; i < n->u.seq.len; i++) {
            EvNode *it = n->u.seq.items[i];
            if (it->kind == EV_N_STARRED) {
                rt_list_extend(l, ev_eval_expr(F, it->u.op.a));
            } else {
                rt_list_append(l, ev_eval_fast(F, it));
            }
        }
        return rt_val_list(l);
    }
    case EV_N_TUPLE: {
        if (n->u.seq.star_pos == 0) {
            int len = n->u.seq.len;
            if (len == 0) return rt_val_tuple(rt_tuple_empty());
            rt_tuple *t = rt_tuple_new_exact(len);
            size_t bsz = sizeof(rt_tuple) + (size_t)len * sizeof(rt_val);
            for (int i = 0; i < len; i++) {
                rt_val v = ev_eval_fast(F, n->u.seq.items[i]);
                t->items[i] = v;
                rt_gc_wb_buf_val(t, bsz, &t->items[i], v);
            }
            return rt_val_tuple(t);
        }
        rt_list *l = rt_list_new();
        for (int i = 0; i < n->u.seq.len; i++) {
            EvNode *it = n->u.seq.items[i];
            if (it->kind == EV_N_STARRED) rt_list_extend(l, ev_eval_expr(F, it->u.op.a));
            else rt_list_append(l, ev_eval_fast(F, it));
        }
        return rt_val_tuple(rt_tuple_from_list(l));
    }
    case EV_N_SET: {
        rt_val s = rt_set_empty(0);
        for (int i = 0; i < n->u.seq.len; i++) {
            EvNode *it = n->u.seq.items[i];
            if (it->kind == EV_N_STARRED) {
                rt_iter iter = rt_val_iter(ev_eval_expr(F, it->u.op.a));
                rt_val v;
                while (rt_iter_next(&iter, &v)) rt_set_add(rt_val_set_ptr(s), v);
            } else {
                rt_set_add(rt_val_set_ptr(s), ev_eval_expr(F, it));
            }
        }
        return s;
    }
    case EV_N_DICT: {
        rt_dict *d = rt_dict_new();
        for (int i = 0; i < n->u.dict.len; i++) {
            EvDictEntry e = n->u.dict.entries[i];
            if (!e.key) {
                rt_dict_update_map(d, ev_eval_expr(F, e.val));
            } else {
                rt_val k = ev_eval_expr(F, e.key);
                rt_val v = ev_eval_expr(F, e.val);
                rt_dict_set(d, k, v);
            }
        }
        return rt_val_dict(d);
    }
    case EV_N_UNARY: {
        rt_val v = ev_eval_fast(F, n->u.op.a);
        switch (n->u.op.op) {
        case EV_OP_UPLUS:  return rt_val_pos(v);
        case EV_OP_UMINUS: return rt_val_neg(v);
        case EV_OP_INVERT: return rt_val_invert(v);
        case EV_OP_NOT:    return rt_val_bool(!rt_vtruthy(v));
        default:           rt_fail("RuntimeError", "unknown unary operator");
        }
    }
    case EV_N_BINOP: {
        rt_val a = ev_eval_leaf(F, n->u.op.a);
        rt_val b = ev_eval_leaf(F, n->u.op.b);
        return ev_apply_binop(n->u.op.op, a, b);
    }
    case EV_N_BOOLOP: {
        rt_val a = ev_eval_fast(F, n->u.op.a);
        if (n->u.op.op == EV_OP_AND) return rt_vtruthy(a) ? ev_eval_fast(F, n->u.op.b) : a;
        return rt_vtruthy(a) ? a : ev_eval_fast(F, n->u.op.b);
    }
    case EV_N_COMPARE: {
        rt_val lhs = ev_eval_fast(F, n->u.cmp.left);
        rt_val res = rt_val_bool(true);
        for (int i = 0; i < n->u.cmp.len; i++) {
            rt_val rhs = ev_eval_fast(F, n->u.cmp.comparators[i]);
            res = ev_apply_cmp(n->u.cmp.ops[i], lhs, rhs);
            if (i + 1 < n->u.cmp.len && !rt_vtruthy(res)) return res;
            lhs = rhs;
        }
        return res;
    }
    case EV_N_IFEXP:
        return rt_vtruthy(ev_eval_fast(F, n->u.ifexp.cond))
            ? ev_eval_fast(F, n->u.ifexp.body)
            : ev_eval_fast(F, n->u.ifexp.orelse);
    case EV_N_WALRUS: {
        rt_val v = ev_eval_fast(F, n->u.walrus.val);
        ev_store_name(F, n->u.walrus.target, v);
        return v;
    }
    case EV_N_ATTR: {
        rt_val obj = ev_eval_fast(F, n->u.attr.obj);
        return rt_val_getattr(obj, n->u.attr.nm ? n->u.attr.nm : rt_name_c(n->u.attr.attr));
    }
    case EV_N_SUBSCRIPT: {
        rt_val obj = ev_eval_fast(F, n->u.sub.obj);
        if (n->u.sub.idx->kind == EV_N_SLICE) {
            EvNode *sl = n->u.sub.idx;
            rt_val lo = sl->u.slice.lower ? ev_eval_expr(F, sl->u.slice.lower) : rt_val_none();
            rt_val up = sl->u.slice.upper ? ev_eval_expr(F, sl->u.slice.upper) : rt_val_none();
            rt_val st = sl->u.slice.step ? ev_eval_expr(F, sl->u.slice.step) : rt_val_none();
            return rt_val_slice(obj, lo, up, st);
        }
        rt_val idx = ev_eval_index(F, n->u.sub.idx);
        return rt_val_getitem(obj, idx);
    }
    case EV_N_CALL: {
        if (n->u.call.callee->kind == EV_N_ATTR) {
            EvNode *cal_attr = n->u.call.callee;
            const rt_name *anm = cal_attr->u.attr.nm ? cal_attr->u.attr.nm : rt_name_c(cal_attr->u.attr.attr);
            rt_val recv = ev_eval_fast(F, cal_attr->u.attr.obj);
            if (rt_val_is_obj(recv) && rt_val_obj_ptr(recv)->cls == &ev_super_cls) {
                int has_kw = 0;
                for (int i = 0; i < n->u.call.nargs; i++) {
                    if (n->u.call.args[i].kw || n->u.call.args[i].is_star || n->u.call.args[i].is_dblstar) { has_kw = 1; break; }
                }
                if (!has_kw) {
                    EvSuperObj *so = (EvSuperObj *)rt_val_obj_ptr(recv);
                    rt_val *vals = n->u.call.nargs > 0 ? (rt_val *)rt_alloc((size_t)n->u.call.nargs * sizeof(rt_val)) : NULL;
                    for (int i = 0; i < n->u.call.nargs; i++) vals[i] = ev_eval_expr(F, n->u.call.args[i].val);
                    return rt_super_call_v(so->cls, so->self, anm, vals, n->u.call.nargs);
                }
            }
            rt_val callee = rt_val_getattr(recv, anm);
            return ev_eval_call(F, callee, n->u.call.args, n->u.call.nargs);
        }
        rt_val callee = ev_eval_fast(F, n->u.call.callee);
        return ev_eval_call(F, callee, n->u.call.args, n->u.call.nargs);
    }
    case EV_N_LAMBDA:
        return ev_make_func(F, n);
    case EV_N_LISTCOMP:
    case EV_N_SETCOMP:
    case EV_N_DICTCOMP:
    case EV_N_GENEXP:
        return ev_eval_comp(F, n);
    default:
        rt_fail("RuntimeError", "unexpected AST node in expression");
    }
}

/* ---- Statement helpers: import, class, with, try ---- */

static double ev_math_arg(rt_val v, const char *fn)
{
    (void)fn;
    if (rt_val_is_float(v)) return rt_val_flt(v);
    if (rt_val_is_int(v)) return (double)rt_val_i48(v);
    if (rt_val_is_bool(v)) return rt_val_i48(v) ? 1.0 : 0.0;
    if (rt_val_is_big(v)) return rt_big_to_double(v);
    if (rt_val_is_obj(v)) {
        rt_val r;
        if (rt_obj_special(v, "__float__", NULL, 0, &r) && rt_val_is_float(r)) return rt_val_flt(r);
        if (rt_obj_special(v, "__index__", NULL, 0, &r)) return ev_math_arg(r, fn);
    }
    rt_fail_fmt("TypeError", "must be real number, not %s", tag_name(v));
}

#define EV_MATH1(name, cfn) \
static rt_val ev_math_##name(rt_val *a, int64_t n) { \
    if (n != 1) rt_fail_fmt("TypeError", "math." #name "() takes exactly one argument (%lld given)", (long long)n); \
    return rt_val_float(cfn(ev_math_arg(a[0], #name))); \
}
EV_MATH1(sin, sin) EV_MATH1(cos, cos) EV_MATH1(tan, tan)
EV_MATH1(asin, asin) EV_MATH1(acos, acos) EV_MATH1(atan, atan)
EV_MATH1(sinh, sinh) EV_MATH1(cosh, cosh) EV_MATH1(tanh, tanh)
EV_MATH1(asinh, asinh) EV_MATH1(acosh, acosh) EV_MATH1(atanh, atanh)
EV_MATH1(exp, exp) EV_MATH1(expm1, expm1) EV_MATH1(exp2, exp2)
EV_MATH1(log2, log2) EV_MATH1(log10, log10) EV_MATH1(log1p, log1p)
EV_MATH1(sqrt, sqrt) EV_MATH1(cbrt, cbrt) EV_MATH1(fabs, fabs)
EV_MATH1(erf, erf) EV_MATH1(erfc, erfc) EV_MATH1(gamma, tgamma) EV_MATH1(lgamma, lgamma)
#undef EV_MATH1

static rt_val ev_math_log(rt_val *a, int64_t n) {
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "log expected 1 or 2 arguments, got %lld", (long long)n);
    double x = ev_math_arg(a[0], "log");
    if (n == 2) return rt_val_float(log(x) / log(ev_math_arg(a[1], "log")));
    return rt_val_float(log(x));
}
static rt_val ev_math_atan2(rt_val *a, int64_t n) {
    if (n != 2) rt_fail_fmt("TypeError", "atan2 expected 2 arguments, got %lld", (long long)n);
    return rt_val_float(atan2(ev_math_arg(a[0], "atan2"), ev_math_arg(a[1], "atan2")));
}
static rt_val ev_math_pow(rt_val *a, int64_t n) {
    if (n != 2) rt_fail_fmt("TypeError", "pow expected 2 arguments, got %lld", (long long)n);
    return rt_val_float(pow(ev_math_arg(a[0], "pow"), ev_math_arg(a[1], "pow")));
}
static rt_val ev_math_fmod(rt_val *a, int64_t n) {
    if (n != 2) rt_fail_fmt("TypeError", "fmod expected 2 arguments, got %lld", (long long)n);
    return rt_val_float(fmod(ev_math_arg(a[0], "fmod"), ev_math_arg(a[1], "fmod")));
}
static rt_val ev_math_copysign(rt_val *a, int64_t n) {
    if (n != 2) rt_fail_fmt("TypeError", "copysign expected 2 arguments, got %lld", (long long)n);
    return rt_val_float(copysign(ev_math_arg(a[0], "copysign"), ev_math_arg(a[1], "copysign")));
}
static rt_val ev_math_hypot(rt_val *a, int64_t n) {
    double s = 0.0;
    for (int64_t i = 0; i < n; i++) s = hypot(s, ev_math_arg(a[i], "hypot"));
    return rt_val_float(s);
}
static rt_val ev_math_floor(rt_val *a, int64_t n) {
    if (n != 1) rt_fail_fmt("TypeError", "math.floor() takes exactly one argument (%lld given)", (long long)n);
    if (rt_val_is_int(a[0]) || rt_val_is_big(a[0])) return a[0];
    if (rt_val_is_bool(a[0])) return rt_val_int(rt_val_i48(a[0]));
    return rt_val_int((rt_int)floor(ev_math_arg(a[0], "floor")));
}
static rt_val ev_math_ceil(rt_val *a, int64_t n) {
    if (n != 1) rt_fail_fmt("TypeError", "math.ceil() takes exactly one argument (%lld given)", (long long)n);
    if (rt_val_is_int(a[0]) || rt_val_is_big(a[0])) return a[0];
    if (rt_val_is_bool(a[0])) return rt_val_int(rt_val_i48(a[0]));
    return rt_val_int((rt_int)ceil(ev_math_arg(a[0], "ceil")));
}
static rt_val ev_math_trunc(rt_val *a, int64_t n) {
    if (n != 1) rt_fail_fmt("TypeError", "math.trunc() takes exactly one argument (%lld given)", (long long)n);
    if (rt_val_is_int(a[0]) || rt_val_is_big(a[0])) return a[0];
    if (rt_val_is_bool(a[0])) return rt_val_int(rt_val_i48(a[0]));
    return rt_val_int((rt_int)trunc(ev_math_arg(a[0], "trunc")));
}
static rt_val ev_math_degrees(rt_val *a, int64_t n) {
    if (n != 1) rt_fail_fmt("TypeError", "math.degrees() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_float(ev_math_arg(a[0], "degrees") * (180.0 / 3.14159265358979323846));
}
static rt_val ev_math_radians(rt_val *a, int64_t n) {
    if (n != 1) rt_fail_fmt("TypeError", "math.radians() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_float(ev_math_arg(a[0], "radians") * (3.14159265358979323846 / 180.0));
}
static rt_val ev_math_isnan(rt_val *a, int64_t n) {
    if (n != 1) rt_fail_fmt("TypeError", "math.isnan() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_bool(isnan(ev_math_arg(a[0], "isnan")) != 0);
}
static rt_val ev_math_isinf(rt_val *a, int64_t n) {
    if (n != 1) rt_fail_fmt("TypeError", "math.isinf() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_bool(isinf(ev_math_arg(a[0], "isinf")) != 0);
}
static rt_val ev_math_isfinite(rt_val *a, int64_t n) {
    if (n != 1) rt_fail_fmt("TypeError", "math.isfinite() takes exactly one argument (%lld given)", (long long)n);
    return rt_val_bool(isfinite(ev_math_arg(a[0], "isfinite")) != 0);
}
static rt_val ev_math_ldexp(rt_val *a, int64_t n) {
    if (n != 2) rt_fail_fmt("TypeError", "ldexp expected 2 arguments, got %lld", (long long)n);
    return rt_val_float(ldexp(ev_math_arg(a[0], "ldexp"), (int)rt_val_as_int(a[1])));
}
static rt_val ev_math_frexp(rt_val *a, int64_t n) {
    if (n != 1) rt_fail_fmt("TypeError", "frexp expected 1 argument, got %lld", (long long)n);
    int exp_v = 0;
    double m = frexp(ev_math_arg(a[0], "frexp"), &exp_v);
    rt_val items[2] = { rt_val_float(m), rt_val_int(exp_v) };
    return rt_val_tuple(rt_tuple_from(2, items));
}
static rt_val ev_math_factorial(rt_val *a, int64_t n) {
    if (n != 1) rt_fail_fmt("TypeError", "factorial() takes exactly one argument (%lld given)", (long long)n);
    int64_t k = rt_val_as_int(a[0]);
    if (k < 0) rt_fail("ValueError", "factorial() not defined for negative values");
    rt_val r = rt_val_int(1);
    for (int64_t i = 2; i <= k; i++) r = rt_val_mul(r, rt_val_int(i));
    return r;
}
static rt_val ev_math_gcd(rt_val *a, int64_t n) {
    rt_val g = rt_val_int(0);
    for (int64_t i = 0; i < n; i++) {
        rt_val v = rt_pint_to_val(rt_iabs(rt_val_as_pint(a[i])));
        while (rt_vtruthy(v)) {
            rt_val r = rt_val_mod(g, v);
            g = v;
            v = r;
        }
    }
    return g;
}
static rt_val ev_math_lcm(rt_val *a, int64_t n) {
    rt_val l = rt_val_int(1);
    for (int64_t i = 0; i < n; i++) {
        rt_val v = rt_pint_to_val(rt_iabs(rt_val_as_pint(a[i])));
        if (!rt_vtruthy(v)) return rt_val_int(0);
        rt_val args2[2] = { l, v };
        rt_val g = ev_math_gcd(args2, 2);
        l = rt_val_mul(rt_val_floordiv(l, g), v);
    }
    return l;
}
static rt_val ev_math_fsum(rt_val *a, int64_t n) {
    if (n != 1) rt_fail_fmt("TypeError", "fsum() takes exactly one argument (%lld given)", (long long)n);
    double s = 0.0;
    rt_iter it = rt_val_iter(a[0]);
    rt_val v;
    while (rt_iter_next(&it, &v)) s += ev_math_arg(v, "fsum");
    return rt_val_float(s);
}
static rt_val ev_math_prod(rt_val *a, int64_t n) {
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "prod() takes 1 or 2 arguments (%lld given)", (long long)n);
    rt_val r = n == 2 ? a[1] : rt_val_int(1);
    rt_iter it = rt_val_iter(a[0]);
    rt_val v;
    while (rt_iter_next(&it, &v)) r = rt_val_mul(r, v);
    return r;
}

static rt_val ev_build_math_module(void)
{
    rt_val mod = rt_mod_register(RT_STR("math"));
    rt_obj *m = rt_val_obj_ptr(mod);
    nm_set(m, "pi", rt_val_float(3.14159265358979323846));
    nm_set(m, "e", rt_val_float(2.71828182845904523536));
    nm_set(m, "tau", rt_val_float(6.28318530717958647692));
    nm_set(m, "inf", rt_val_float((double)INFINITY));
    nm_set(m, "nan", rt_val_float((double)NAN));
#define MREG(name) nm_set(m, #name, rt_val_func(rt_func_new(ev_math_##name, #name, -1, 0, NULL)))
    MREG(sin); MREG(cos); MREG(tan); MREG(asin); MREG(acos); MREG(atan); MREG(atan2);
    MREG(sinh); MREG(cosh); MREG(tanh); MREG(asinh); MREG(acosh); MREG(atanh);
    MREG(exp); MREG(expm1); MREG(exp2); MREG(log); MREG(log2); MREG(log10); MREG(log1p);
    MREG(sqrt); MREG(cbrt); MREG(pow); MREG(fabs); MREG(floor); MREG(ceil); MREG(trunc);
    MREG(fmod); MREG(copysign); MREG(hypot); MREG(degrees); MREG(radians);
    MREG(erf); MREG(erfc); MREG(gamma); MREG(lgamma);
    MREG(isnan); MREG(isinf); MREG(isfinite); MREG(ldexp); MREG(frexp);
    MREG(factorial); MREG(gcd); MREG(lcm); MREG(fsum); MREG(prod);
#undef MREG
    return mod;
}

static bool ev_hydrate_module_attr(rt_val mod, const rt_name *nm);

static bool ev_dyn_import(rt_str full, rt_val *out);

static rt_val ev_import_module(const char *name)
{
    rt_dict *mods = rt_sys_modules();
    rt_val key = cstr_val(name);
    rt_val m;
    const char *last_dot = strrchr(name, '.');
    rt_val parent = rt_val_none();
    if (last_dot) {
        char *pname = ev_strndup(name, (size_t)(last_dot - name));
        parent = ev_import_module(pname);
    }
    bool found = false;
    if (rt_dict_lookup(mods, key, &m)) found = true;
    else if (strcmp(name, "math") == 0) { m = ev_build_math_module(); found = true; }
    else if (rt_native_module_exists(name)) { m = rt_native_module(name); found = true; }
    else if (rt_mod_run_lazy(make_str(name, strlen(name)), &m)) found = true;
    else if (ev_dyn_import(make_str(name, strlen(name)), &m)) found = true;
    if (!found) rt_fail_fmt("ModuleNotFoundError", "No module named '%s'", name);
    if (last_dot && rt_val_is_obj(parent)) {
        const rt_name *child_nm = rt_name_c(last_dot + 1);
        rt_val existing;
        if (!rt_obj_extra_get(rt_val_obj_ptr(parent), child_nm, &existing)) {
            rt_val_setattr(parent, child_nm, m);
        }
    }
    return m;
}

static EvRes ev_exec_with_step(EvFrame *F, EvWithItem *items, int idx, int nitems, EvNode *body)
{
    if (idx >= nitems) return ev_exec_suite(F, body);

    rt_val mgr = ev_eval_expr(F, items[idx].ctx);
    rt_val entered = rt_with_enter(mgr);

    EvRes res = ev_res_none();
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        if (items[idx].target) ev_assign_target(F, items[idx].target, entered);
        res = ev_exec_with_step(F, items, idx + 1, nitems, body);
        rt_try_pop(&t);
    } else {
        rt_val exc = rt_try_caught(&t);
        if (!rt_with_exit(mgr, exc)) rt_raise_again(exc);
        return ev_res_none();
    }
    (void)rt_with_exit_none(mgr);
    return res;
}

static EvRes ev_exec_try_core(EvFrame *F, EvNode *n)
{
    EvRes res = ev_res_none();
    volatile int raised = 0;
    volatile rt_val exc_v = rt_val_none();

    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        res = ev_exec_suite(F, n->u.trystmt.body);
        rt_try_pop(&t);
    } else {
        exc_v = rt_try_caught(&t);
        raised = 1;
    }

    if (!raised) {
        if (res.flow == EV_FLOW_NONE && n->u.trystmt.orelse) {
            return ev_exec_suite(F, n->u.trystmt.orelse);
        }
        return res;
    }

    rt_val exc = exc_v;
    for (int i = 0; i < n->u.trystmt.nhandlers; i++) {
        EvHandler *h = &n->u.trystmt.handlers[i];
        int matched = 1;
        if (h->type) {
            rt_val spec = ev_eval_expr(F, h->type);
            matched = rt_exc_match_val(exc, spec) ? 1 : 0;
        }
        if (!matched) continue;

        rt_handler_enter(exc);
        if (h->name_node) ev_store_name(F, h->name_node, exc);

        EvRes hres = ev_res_none();
        rt_try ht;
        rt_try_push(&ht);
        if (RT_SETJMP(ht.jb) == 0) {
            hres = ev_exec_suite(F, h->body);
            rt_try_pop(&ht);
        } else {
            rt_val hexc = rt_try_caught(&ht);
            if (h->name_node) {
                rt_try dt;
                rt_try_push(&dt);
                if (RT_SETJMP(dt.jb) == 0) {
                    ev_del_name(F, h->name_node);
                    rt_try_pop(&dt);
                } else {
                    (void)rt_try_caught(&dt);
                }
            }
            rt_handler_exit(&t);
            rt_raise_again(hexc);
        }
        if (h->name_node) {
            rt_try dt;
            rt_try_push(&dt);
            if (RT_SETJMP(dt.jb) == 0) {
                ev_del_name(F, h->name_node);
                rt_try_pop(&dt);
            } else {
                (void)rt_try_caught(&dt);
            }
        }
        rt_handler_exit(&t);
        return hres;
    }

    rt_raise_again(exc);
}

static void ev_exec_classdef(EvFrame *F, EvNode *n)
{
    int nd = n->u.cls.ndecos;
    rt_val *decos = nd > 0 ? (rt_val *)rt_alloc((size_t)nd * sizeof(rt_val)) : NULL;
    for (int i = 0; i < nd; i++) decos[i] = ev_eval_expr(F, n->u.cls.decos[i]);

    rt_list *bases_l = rt_list_new();
    rt_dict *kw = NULL;
    for (int i = 0; i < n->u.cls.nargs; i++) {
        EvCallArg a = n->u.cls.args[i];
        if (a.kw) {
            if (!kw) kw = rt_dict_new();
            rt_val v = ev_eval_expr(F, a.val);
            rt_dict_set(kw, cstr_val(a.kw), v);
        } else if (a.is_dblstar) {
            if (!kw) kw = rt_dict_new();
            rt_val v = ev_eval_expr(F, a.val);
            rt_dict_update_map(kw, v);
        } else if (a.is_star) {
            rt_list_extend(bases_l, ev_eval_expr(F, a.val));
        } else {
            rt_list_append(bases_l, ev_eval_expr(F, a.val));
        }
    }

    rt_val meta = rt_val_class(&rt_type_type);
    const char **kn = NULL;
    rt_val *kv = NULL;
    int64_t nkw = 0;
    if (kw && kw->len > 0) {
        rt_val mkey = cstr_val("metaclass");
        if (rt_dict_lookup(kw, mkey, &meta)) {
            rt_dict_delete(kw, mkey);
        }
        if (kw->len > 0) {
            kn = (const char **)rt_alloc((size_t)kw->len * sizeof(const char *));
            kv = (rt_val *)rt_alloc((size_t)kw->len * sizeof(rt_val));
            for (int64_t i = 0; i < kw->nent; i++) {
                if (rt_val_is_dummy(kw->ent[i].key)) continue;
                if (!rt_val_is_str(kw->ent[i].key)) rt_fail("TypeError", "keywords must be strings");
                kn[nkw] = rt_val_str_ptr(kw->ent[i].key)->p;
                kv[nkw] = kw->ent[i].value;
                nkw++;
            }
        }
    }

    rt_val name_v = cstr_val(n->u.cls.name);
    rt_val bases_v = rt_val_tuple(rt_tuple_from_list(bases_l));
    rt_val prep = rt_cls_prepare(meta, name_v, bases_v, kn, kv, nkw);
    rt_val win_meta = rt_val_tuple_ptr(prep)->items[0];
    rt_val ns = rt_val_tuple_ptr(prep)->items[1];

    /* Populate __module__ and __qualname__ in class namespace */
    rt_val mod_name = cstr_val("__main__");
    (void)ev_global_try_get_nm(F, ev_nm_name, &mod_name);
    rt_val_setitem(ns, cstr_val("__module__"), mod_name);
    rt_val_setitem(ns, cstr_val("__qualname__"), cstr_val(n->u.cls.scope->qualname));

    EvScope *csc = n->u.cls.scope;
    EvFrame cframe;
    memset(&cframe, 0, sizeof cframe);
    cframe.scope = csc;
    cframe.globals = F->globals;
    cframe.locals = ns;
    cframe.builtins = F->builtins;
    cframe.mode = EV_MODE_EXEC;
    cframe.prev = ev_cur_frame;
    if (csc->nlocals > 0) {
        cframe.slots = (rt_val *)rt_alloc((size_t)csc->nlocals * sizeof(rt_val));
        for (int i = 0; i < csc->nlocals; i++) {
            cframe.slots[i] = csc->is_cell[i] ? rt_cell_new() : ev_val_dummy();
        }
    }
    if (csc->nfrees > 0) {
        cframe.frees = (rt_val *)rt_alloc((size_t)csc->nfrees * sizeof(rt_val));
        for (int i = 0; i < csc->nfrees; i++) {
            EvFreeSpec fs = csc->frees[i];
            cframe.frees[i] = fs.from_free ? F->frees[fs.parent_idx] : F->slots[fs.parent_idx];
        }
    }

    EvFrame *saved = ev_cur_frame;
    ev_cur_frame = &cframe;
    rt_try ct;
    rt_try_push(&ct);
    if (RT_SETJMP(ct.jb) == 0) {
        (void)ev_exec_suite(&cframe, n->u.cls.body);
        rt_try_pop(&ct);
        ev_cur_frame = saved;
    } else {
        rt_val exc = rt_try_caught(&ct);
        ev_cur_frame = saved;
        rt_raise_again(exc);
    }

    rt_list *cpos = rt_list_new();
    rt_list_append(cpos, name_v);
    rt_list_append(cpos, bases_v);
    rt_list_append(cpos, ns);
    rt_val cls = rt_call_ex(win_meta, cpos, (kw && kw->len > 0) ? kw : NULL);

    if (csc->needs_class_cell && csc->class_cell_slot >= 0) {
        (void)rt_cell_set(cframe.slots[csc->class_cell_slot], cls);
    }

    for (int i = nd - 1; i >= 0; i--) {
        cls = rt_val_call(decos[i], &cls, 1);
    }
    ev_store_name(F, n->u.cls.bind_node, cls);
}

static EvRes ev_exec_stmt(EvFrame *F, EvNode *n)
{
    switch (n->kind) {
    case EV_N_PASS:
    case EV_N_GLOBAL:
    case EV_N_NONLOCAL:
        return ev_res_none();
    case EV_N_BREAK: {
        EvRes r = { EV_FLOW_BREAK, rt_val_none() };
        return r;
    }
    case EV_N_CONTINUE: {
        EvRes r = { EV_FLOW_CONTINUE, rt_val_none() };
        return r;
    }
    case EV_N_RETURN: {
        EvRes r;
        r.flow = EV_FLOW_RETURN;
        r.val = n->u.op.a ? ev_eval_fast(F, n->u.op.a) : rt_val_none();
        return r;
    }
    case EV_N_EXPR_STMT: {
        rt_val v = ev_eval_expr(F, n->u.op.a);
        if (F->mode == EV_MODE_SINGLE && F->scope->kind == EV_SCOPE_MODULE && !rt_val_is_none(v)) {
            rt_write(rt_val_repr(v));
            rt_write(RT_STR("\n"));
        }
        return ev_res_none();
    }
    case EV_N_ASSIGN: {
        rt_val v = ev_eval_fast(F, n->u.assign.val);
        for (int i = 0; i < n->u.assign.ntargets; i++) {
            ev_assign_target(F, n->u.assign.targets[i], v);
        }
        return ev_res_none();
    }
    case EV_N_AUGASSIGN: {
        EvNode *t = n->u.aug.target;
        if (t->kind == EV_N_NAME) {
            rt_val lhs = ev_eval_fast(F, t);
            rt_val rhs = ev_eval_fast(F, n->u.aug.val);
            rt_val res = ev_apply_augop(n->u.aug.op, lhs, rhs);
            if (t->u.name.var_kind == EV_VAR_LOCAL) F->slots[t->u.name.slot] = res;
            else ev_store_name(F, t, res);
        } else if (t->kind == EV_N_ATTR) {
            rt_val obj = ev_eval_fast(F, t->u.attr.obj);
            const rt_name *nm = t->u.attr.nm ? t->u.attr.nm : rt_name_c(t->u.attr.attr);
            rt_val lhs = rt_val_getattr(obj, nm);
            rt_val rhs = ev_eval_fast(F, n->u.aug.val);
            rt_val_setattr(obj, nm, ev_apply_augop(n->u.aug.op, lhs, rhs));
        } else if (t->kind == EV_N_SUBSCRIPT) {
            rt_val obj = ev_eval_expr(F, t->u.sub.obj);
            if (t->u.sub.idx->kind == EV_N_SLICE) {
                EvNode *sl = t->u.sub.idx;
                rt_val lo = sl->u.slice.lower ? ev_eval_expr(F, sl->u.slice.lower) : rt_val_none();
                rt_val up = sl->u.slice.upper ? ev_eval_expr(F, sl->u.slice.upper) : rt_val_none();
                rt_val st = sl->u.slice.step ? ev_eval_expr(F, sl->u.slice.step) : rt_val_none();
                rt_val lhs = rt_val_slice(obj, lo, up, st);
                rt_val rhs = ev_eval_expr(F, n->u.aug.val);
                rt_val_setslice(obj, lo, up, st, ev_apply_augop(n->u.aug.op, lhs, rhs));
            } else {
                rt_val idx = ev_eval_index(F, t->u.sub.idx);
                rt_val lhs = rt_val_getitem(obj, idx);
                rt_val rhs = ev_eval_expr(F, n->u.aug.val);
                rt_val_setitem(obj, idx, ev_apply_augop(n->u.aug.op, lhs, rhs));
            }
        }
        return ev_res_none();
    }
    case EV_N_ANNASSIGN: {
        if (n->u.ann.val) {
            rt_val v = ev_eval_expr(F, n->u.ann.val);
            ev_assign_target(F, n->u.ann.target, v);
        }
        if (F->scope->kind != EV_SCOPE_FUNC && n->u.ann.target->kind == EV_N_NAME) {
            rt_val ann = ev_eval_expr(F, n->u.ann.ann);
            rt_val target_map = (!rt_val_is_none(F->locals)) ? F->locals : F->globals;
            if (rt_val_is_dict(target_map) || rt_val_is_obj(target_map)) {
                rt_val anns;
                if (!ev_mapping_try_get_nm(target_map, ev_nm_annotations, &anns) || !rt_val_is_dict(anns)) {
                    anns = rt_val_dict(rt_dict_new());
                    if (rt_val_is_dict(target_map)) dict_set_name(rt_val_dict_ptr(target_map), ev_nm_annotations, anns);
                    else rt_val_setitem(target_map, rt_val_str_ptr_val(&ev_nm_annotations->s), anns);
                }
                const rt_name *tnm = n->u.ann.target->u.name.nm ? n->u.ann.target->u.name.nm : rt_name_c(n->u.ann.target->u.name.id);
                dict_set_name(rt_val_dict_ptr(anns), tnm, ann);
            }
        }
        return ev_res_none();
    }
    case EV_N_DEL:
        for (int i = 0; i < n->u.seq.len; i++) ev_del_target(F, n->u.seq.items[i]);
        return ev_res_none();
    case EV_N_RAISE:
        if (!n->u.op.a) rt_reraise();
        if (n->u.op.b) {
            rt_val e = ev_eval_expr(F, n->u.op.a);
            rt_val c = ev_eval_expr(F, n->u.op.b);
            rt_raise_from(e, c);
        } else {
            rt_val e = ev_eval_expr(F, n->u.op.a);
            rt_raise_val(e);
        }
    case EV_N_ASSERT: {
        rt_val test = ev_eval_expr(F, n->u.op.a);
        if (!rt_vtruthy(test)) {
            if (n->u.op.b) {
                rt_val msg = ev_eval_expr(F, n->u.op.b);
                rt_raise_val(rt_exc_make(&rt_exc_AssertionError, 1, &msg));
            }
            rt_assert_fail();
        }
        return ev_res_none();
    }
    case EV_N_IF:
        if (rt_vtruthy(ev_eval_fast(F, n->u.ifstmt.test))) {
            return ev_exec_suite(F, n->u.ifstmt.body);
        } else if (n->u.ifstmt.orelse) {
            return ev_exec_suite(F, n->u.ifstmt.orelse);
        }
        return ev_res_none();
    case EV_N_WHILE: {
        int broke = 0;
        while (rt_vtruthy(ev_eval_fast(F, n->u.ifstmt.test))) {
            EvRes r = ev_exec_suite(F, n->u.ifstmt.body);
            if (r.flow == EV_FLOW_BREAK) { broke = 1; break; }
            if (r.flow == EV_FLOW_CONTINUE) continue;
            if (r.flow == EV_FLOW_RETURN) return r;
        }
        if (!broke && n->u.ifstmt.orelse) return ev_exec_suite(F, n->u.ifstmt.orelse);
        return ev_res_none();
    }
    case EV_N_FOR: {
        rt_iter it = rt_val_iter(ev_eval_expr(F, n->u.forstmt.iter));
        rt_val item;
        int broke = 0;
        while (rt_iter_next(&it, &item)) {
            ev_assign_target(F, n->u.forstmt.target, item);
            EvRes r = ev_exec_suite(F, n->u.forstmt.body);
            if (r.flow == EV_FLOW_BREAK) { broke = 1; break; }
            if (r.flow == EV_FLOW_CONTINUE) continue;
            if (r.flow == EV_FLOW_RETURN) return r;
        }
        if (!broke && n->u.forstmt.orelse) return ev_exec_suite(F, n->u.forstmt.orelse);
        return ev_res_none();
    }
    case EV_N_TRY: {
        if (n->u.trystmt.is_star) ev_not_impl("except* (exception groups) in eval/exec are not implemented yet");
        if (!n->u.trystmt.finalbody) return ev_exec_try_core(F, n);
        EvRes res = ev_res_none();
        volatile int has_exc = 0;
        volatile rt_val exc_v = rt_val_none();
        rt_try ft;
        rt_try_push(&ft);
        if (RT_SETJMP(ft.jb) == 0) {
            res = ev_exec_try_core(F, n);
            rt_try_pop(&ft);
        } else {
            exc_v = rt_try_caught(&ft);
            has_exc = 1;
        }
        EvRes fres = ev_exec_suite(F, n->u.trystmt.finalbody);
        if (fres.flow != EV_FLOW_NONE) return fres;
        if (has_exc) { rt_val exc = exc_v; rt_raise_again(exc); }
        return res;
    }
    case EV_N_WITH:
        return ev_exec_with_step(F, n->u.withstmt.items, 0, n->u.withstmt.nitems, n->u.withstmt.body);
    case EV_N_MATCH: {
        rt_val subj = ev_eval_expr(F, n->u.matchstmt.subject);
        for (int i = 0; i < n->u.matchstmt.ncases; i++) {
            EvMatchCase *mc = &n->u.matchstmt.cases[i];
            if (!ev_match_pattern(F, mc->pat, subj)) continue;
            if (mc->guard && !rt_vtruthy(ev_eval_expr(F, mc->guard))) continue;
            return ev_exec_suite(F, mc->body);
        }
        return ev_res_none();
    }
    case EV_N_FUNCDEF: {
        int nd = n->u.func.ndecos;
        rt_val *decos = nd > 0 ? (rt_val *)rt_alloc((size_t)nd * sizeof(rt_val)) : NULL;
        for (int i = 0; i < nd; i++) decos[i] = ev_eval_expr(F, n->u.func.decos[i]);
        rt_val fnv = ev_make_func(F, n);
        for (int i = nd - 1; i >= 0; i--) {
            fnv = rt_val_call(decos[i], &fnv, 1);
        }
        ev_store_name(F, n->u.func.bind_node, fnv);
        return ev_res_none();
    }
    case EV_N_CLASSDEF:
        ev_exec_classdef(F, n);
        return ev_res_none();
    case EV_N_IMPORT: {
        for (int i = 0; i < n->u.imp.naliases; i++) {
            EvAlias a = n->u.imp.aliases[i];
            rt_val mod = ev_import_module(a.name);
            if (!a.asname) {
                const char *dot = strchr(a.name, '.');
                if (dot) {
                    mod = ev_import_module(ev_strndup(a.name, (size_t)(dot - a.name)));
                }
            }
            ev_store_name(F, a.bind_node, mod);
        }
        return ev_res_none();
    }
    case EV_N_IMPORT_FROM: {
        const char *target_mod = n->u.imp.module;
        if (n->u.imp.level > 0) {
            rt_val pkg_v;
            if (!ev_mapping_try_get_nm(F->globals, ev_nm_package, &pkg_v) || !rt_val_is_str(pkg_v) || rt_val_str_ptr(pkg_v)->len == 0) {
                rt_fail("ImportError", "attempted relative import with no known parent package");
            }
            const char *p = rt_val_str_ptr(pkg_v)->p;
            size_t plen = (size_t)rt_val_str_ptr(pkg_v)->len;
            int up = n->u.imp.level - 1;
            while (up > 0) {
                while (plen > 0 && p[plen - 1] != '.') plen--;
                if (plen == 0) rt_fail("ImportError", "attempted relative import beyond top-level package");
                plen--; /* drop the dot */
                up--;
            }
            if (target_mod && target_mod[0]) {
                size_t mlen = strlen(target_mod);
                char *buf = rt_alloc_atomic(plen + 1 + mlen + 1);
                memcpy(buf, p, plen);
                buf[plen] = '.';
                memcpy(buf + plen + 1, target_mod, mlen + 1);
                target_mod = buf;
            } else {
                target_mod = ev_strndup(p, plen);
            }
        } else if (!target_mod) {
            rt_fail("ImportError", "attempted relative import with no known parent package");
        }
        rt_val mod = ev_import_module(target_mod);
        if (n->u.imp.is_star) {
            rt_val d = rt_val_getattr(mod, ev_nm_dict);
            rt_val all_v = rt_val_getattr_default(mod, ev_nm_all, rt_val_none());
            if (!rt_val_is_none(all_v)) {
                rt_iter ait = rt_val_iter(all_v);
                rt_val aname;
                rt_val dflt = ev_val_dummy();
                while (rt_iter_next(&ait, &aname)) {
                    if (!rt_val_is_str(aname)) continue;
                    const rt_name *nm = rt_name_intern(*rt_val_str_ptr(aname));
                    rt_val v = rt_val_getattr_default(mod, nm, dflt);
                    if (rt_val_is_dummy(v)) continue;
                    EvNode tmp;
                    memset(&tmp, 0, sizeof tmp);
                    tmp.kind = EV_N_NAME;
                    tmp.u.name.id = nm->s.p;
                    tmp.u.name.nm = nm;
                    tmp.u.name.var_kind = EV_VAR_CLASS_NAME;
                    ev_store_name(F, &tmp, v);
                }
                return ev_res_none();
            }
            if (rt_val_is_dict(d)) {
                rt_dict *dd = rt_val_dict_ptr(d);
                rt_val target_map = (!rt_val_is_none(F->locals)) ? F->locals : F->globals;
                rt_dict *target_dict = rt_val_is_dict(target_map) ? rt_val_dict_ptr(target_map) : NULL;
                for (int64_t i = 0; i < dd->nent; i++) {
                    if (!rt_val_is_str(dd->ent[i].key)) continue;
                    rt_str k = *rt_val_str_ptr(dd->ent[i].key);
                    if (k.len > 0 && k.p[0] == '_') continue;
                    if (target_dict) {
                        rt_dict_set(target_dict, dd->ent[i].key, dd->ent[i].value);
                        continue;
                    }
                    EvNode tmp;
                    memset(&tmp, 0, sizeof tmp);
                    tmp.kind = EV_N_NAME;
                    tmp.u.name.id = ev_strndup(k.p, (size_t)k.len);
                    tmp.u.name.nm = rt_name_intern(k);
                    tmp.u.name.var_kind = EV_VAR_CLASS_NAME;
                    ev_store_name(F, &tmp, dd->ent[i].value);
                }
            }
            return ev_res_none();
        }
        for (int i = 0; i < n->u.imp.naliases; i++) {
            EvAlias a = n->u.imp.aliases[i];
            const rt_name *nm = rt_name_c(a.name);
            if (!rt_val_hasattr(mod, nm)) {
                size_t mlen = strlen(target_mod), alen = strlen(a.name);
                char *sub = rt_alloc_atomic(mlen + 1 + alen + 1);
                memcpy(sub, target_mod, mlen);
                sub[mlen] = '.';
                memcpy(sub + mlen + 1, a.name, alen + 1);
                rt_val submod;
                if (ev_dyn_import(make_str(sub, mlen + 1 + alen), &submod)) {
                    ev_store_name(F, a.bind_node, submod);
                    continue;
                }
                if (!ev_hydrate_module_attr(mod, nm)) {
                    rt_fail_fmt("ImportError", "cannot import name '%s' from '%s'", a.name, target_mod);
                }
            }
            ev_store_name(F, a.bind_node, rt_val_getattr(mod, nm));
        }
        return ev_res_none();
    }
    case EV_N_SUITE:
        return ev_exec_suite(F, n);
    default:
        rt_fail("RuntimeError", "unexpected AST node in statement");
    }
}

static EvRes ev_exec_suite(EvFrame *F, EvNode *suite)
{
    if (!suite) return ev_res_none();
    if (suite->kind != EV_N_SUITE) return ev_exec_stmt(F, suite);
    for (int i = 0; i < suite->u.seq.len; i++) {
        EvRes r = ev_exec_stmt(F, suite->u.seq.items[i]);
        if (r.flow != EV_FLOW_NONE) return r;
    }
    return ev_res_none();
}

/* =========================================================================
 * Stage 4b: Resumable Bytecode Compiler & VM (Generators, Coroutines, Async)
 * ========================================================================= */

typedef enum {
    EV_OP_NOP = 0,
    EV_OP_EVAL_EXPR,
    EV_OP_EXEC_STMT,
    EV_OP_PUSH_NONE,
    EV_OP_PUSH_BOOL,
    EV_OP_PUSH_EXC_CLS,
    EV_OP_POP,
    EV_OP_DUP,
    EV_OP_DUP2,
    EV_OP_ROT2,
    EV_OP_ROT3,
    EV_OP_ASSIGN_TARGET,
    EV_OP_STORE_NAME,
    EV_OP_LOAD_NAME,
    EV_OP_UNARY,
    EV_OP_BINOP,
    EV_OP_AUGOP,
    EV_OP_CMP,
    EV_OP_GETATTR,
    EV_OP_SETATTR,
    EV_OP_GETITEM,
    EV_OP_SETITEM,
    EV_OP_SLICE_GET,
    EV_OP_SLICE_SET,
    EV_OP_BUILD_SLICE,
    EV_OP_BUILD_LIST,
    EV_OP_BUILD_TUPLE,
    EV_OP_BUILD_SET,
    EV_OP_BUILD_DICT,
    EV_OP_LIST_APPEND,
    EV_OP_LIST_EXTEND,
    EV_OP_SET_ADD,
    EV_OP_DICT_SET,
    EV_OP_DICT_UPDATE,
    EV_OP_CALL_STAR_EXTEND,
    EV_OP_CALL_KW_SET,
    EV_OP_CALL_KW_MERGE,
    EV_OP_CALL_EX,
    EV_OP_FORMAT_VAL,
    EV_OP_STR_JOIN,
    EV_OP_PUSH_STR_LIT,
    EV_OP_JUMP,
    EV_OP_JUMP_IF_FALSE,
    EV_OP_JUMP_IF_TRUE,
    EV_OP_JUMP_IF_FALSE_OR_POP,
    EV_OP_JUMP_IF_TRUE_OR_POP,
    EV_OP_GET_ITER,
    EV_OP_FOR_ITER,
    EV_OP_PUSH_LOOP,
    EV_OP_POP_BLOCK,
    EV_OP_UNWIND_JUMP,
    EV_OP_PUSH_TRY,
    EV_OP_PUSH_FINALLY,
    EV_OP_FINALLY_ENTER_NORMAL,
    EV_OP_END_FINALLY,
    EV_OP_EXC_MATCH,
    EV_OP_ENTER_HANDLER,
    EV_OP_EXIT_HANDLER,
    EV_OP_RAISE,
    EV_OP_RAISE_TOP_AGAIN,
    EV_OP_WITH_ENTER,
    EV_OP_WITH_AENTER,
    EV_OP_PUSH_WITH,
    EV_OP_WITH_LEAVE_NORMAL,
    EV_OP_WITH_EXIT_NONE,
    EV_OP_WITH_AEXIT_NONE,
    EV_OP_WITH_EXIT_EXC,
    EV_OP_WITH_AEXIT_EXC,
    EV_OP_AITER,
    EV_OP_ANEXT,
    EV_OP_MATCH_PAT,
    EV_OP_ASSERT_FAIL,
    EV_OP_YIELD,
    EV_OP_YIELD_AGEN,
    EV_OP_START_YIELD_FROM,
    EV_OP_START_AWAIT,
    EV_OP_STEP_SUBITER,
    EV_OP_RETURN,
    EV_OP_COMP_PUSH_FRAME,
    EV_OP_COMP_POP_FRAME
} EvOpCode;

typedef struct {
    EvOpCode op;
    int arg;
    int arg2;
} EvInsn;

struct EvBC {
    EvInsn *code;
    int len, cap;
    EvNode **nodes;
    int nnodes, cap_nodes;
    EvPattern **pats;
    int npats, cap_pats;
    const char **strs;
    size_t *str_lens;
    int nstrs, cap_strs;
    const rt_name **names;
    int nnames, cap_names;
    int is_async;
    int is_gen;
};

typedef struct {
    int *break_patches;
    int nbreaks, cap_breaks;
    int cont_ip;
    int loop_depth;
} EvBCLoop;

typedef struct {
    EvBC *bc;
    EvBCLoop loops[64];
    int nloops;
} EvBCBuilder;

static int ev_bc_emit(EvBCBuilder *B, EvOpCode op, int arg, int arg2)
{
    EvBC *bc = B->bc;
    if (bc->len == bc->cap) {
        int ncap = bc->cap ? bc->cap * 2 : 32;
        EvInsn *ni = (EvInsn *)rt_alloc((size_t)ncap * sizeof(EvInsn));
        if (bc->len > 0) memcpy(ni, bc->code, (size_t)bc->len * sizeof(EvInsn));
        bc->code = ni;
        bc->cap = ncap;
    }
    int idx = bc->len++;
    bc->code[idx].op = op;
    bc->code[idx].arg = arg;
    bc->code[idx].arg2 = arg2;
    return idx;
}

static int ev_bc_add_node(EvBCBuilder *B, EvNode *n)
{
    EvBC *bc = B->bc;
    if (bc->nnodes == bc->cap_nodes) {
        int ncap = bc->cap_nodes ? bc->cap_nodes * 2 : 16;
        EvNode **nn = (EvNode **)rt_alloc((size_t)ncap * sizeof(EvNode *));
        if (bc->nnodes > 0) memcpy(nn, bc->nodes, (size_t)bc->nnodes * sizeof(EvNode *));
        bc->nodes = nn;
        bc->cap_nodes = ncap;
    }
    bc->nodes[bc->nnodes] = n;
    return bc->nnodes++;
}

static int ev_bc_add_pat(EvBCBuilder *B, EvPattern *p)
{
    EvBC *bc = B->bc;
    if (bc->npats == bc->cap_pats) {
        int ncap = bc->cap_pats ? bc->cap_pats * 2 : 8;
        EvPattern **np = (EvPattern **)rt_alloc((size_t)ncap * sizeof(EvPattern *));
        if (bc->npats > 0) memcpy(np, bc->pats, (size_t)bc->npats * sizeof(EvPattern *));
        bc->pats = np;
        bc->cap_pats = ncap;
    }
    bc->pats[bc->npats] = p;
    return bc->npats++;
}

static int ev_bc_add_str(EvBCBuilder *B, const char *s, size_t len)
{
    EvBC *bc = B->bc;
    if (bc->nstrs == bc->cap_strs) {
        int ncap = bc->cap_strs ? bc->cap_strs * 2 : 16;
        const char **ns = (const char **)rt_alloc((size_t)ncap * sizeof(const char *));
        size_t *nl = (size_t *)rt_alloc_atomic((size_t)ncap * sizeof(size_t));
        if (bc->nstrs > 0) {
            memcpy(ns, bc->strs, (size_t)bc->nstrs * sizeof(const char *));
            memcpy(nl, bc->str_lens, (size_t)bc->nstrs * sizeof(size_t));
        }
        bc->strs = ns;
        bc->str_lens = nl;
        bc->cap_strs = ncap;
    }
    bc->strs[bc->nstrs] = s;
    bc->str_lens[bc->nstrs] = len;
    return bc->nstrs++;
}

static int ev_bc_add_name(EvBCBuilder *B, const rt_name *nm)
{
    EvBC *bc = B->bc;
    if (bc->nnames == bc->cap_names) {
        int ncap = bc->cap_names ? bc->cap_names * 2 : 16;
        const rt_name **nn = (const rt_name **)rt_alloc((size_t)ncap * sizeof(const rt_name *));
        if (bc->nnames > 0) memcpy(nn, bc->names, (size_t)bc->nnames * sizeof(const rt_name *));
        bc->names = nn;
        bc->cap_names = ncap;
    }
    bc->names[bc->nnames] = nm;
    return bc->nnames++;
}

static void ev_bc_patch(EvBCBuilder *B, int insn_idx, int target_ip)
{
    B->bc->code[insn_idx].arg = target_ip;
}

static void ev_bc_push_loop_ctx(EvBCBuilder *B, int cont_ip)
{
    if (B->nloops >= 64) rt_fail("SyntaxError", "too many nested loops");
    EvBCLoop *L = &B->loops[B->nloops];
    memset(L, 0, sizeof *L);
    L->cont_ip = cont_ip;
    L->loop_depth = B->nloops + 1;
    B->nloops++;
}

static void ev_bc_add_break_patch(EvBCBuilder *B, int insn_idx)
{
    EvBCLoop *L = &B->loops[B->nloops - 1];
    if (L->nbreaks == L->cap_breaks) {
        int ncap = L->cap_breaks ? L->cap_breaks * 2 : 4;
        int *nb = (int *)rt_alloc_atomic((size_t)ncap * sizeof(int));
        if (L->nbreaks > 0) memcpy(nb, L->break_patches, (size_t)L->nbreaks * sizeof(int));
        L->break_patches = nb;
        L->cap_breaks = ncap;
    }
    L->break_patches[L->nbreaks++] = insn_idx;
}

static void ev_bc_pop_loop_ctx(EvBCBuilder *B, int break_target_ip)
{
    EvBCLoop *L = &B->loops[--B->nloops];
    for (int i = 0; i < L->nbreaks; i++) {
        ev_bc_patch(B, L->break_patches[i], break_target_ip);
    }
}

static int ev_node_suspends(EvNode *n)
{
    if (!n) return 0;
    switch (n->kind) {
    case EV_N_YIELD:
    case EV_N_YIELD_FROM:
    case EV_N_AWAIT:
    case EV_N_ASYNC_FOR:
    case EV_N_ASYNC_WITH:
        return 1;
    case EV_N_FUNCDEF:
    case EV_N_LAMBDA:
    case EV_N_CLASSDEF:
    case EV_N_GENEXP:
        return 0;
    case EV_N_UNARY: case EV_N_STARRED: case EV_N_EXPR_STMT: case EV_N_RETURN:
        return ev_node_suspends(n->u.op.a);
    case EV_N_BINOP: case EV_N_BOOLOP: case EV_N_RAISE: case EV_N_ASSERT:
        return ev_node_suspends(n->u.op.a) || ev_node_suspends(n->u.op.b);
    case EV_N_COMPARE:
        if (ev_node_suspends(n->u.cmp.left)) return 1;
        for (int i = 0; i < n->u.cmp.len; i++) if (ev_node_suspends(n->u.cmp.comparators[i])) return 1;
        return 0;
    case EV_N_IFEXP:
        return ev_node_suspends(n->u.ifexp.cond) || ev_node_suspends(n->u.ifexp.body) || ev_node_suspends(n->u.ifexp.orelse);
    case EV_N_WALRUS:
        return ev_node_suspends(n->u.walrus.val);
    case EV_N_ATTR:
        return ev_node_suspends(n->u.attr.obj);
    case EV_N_SUBSCRIPT:
        return ev_node_suspends(n->u.sub.obj) || ev_node_suspends(n->u.sub.idx);
    case EV_N_SLICE:
        return ev_node_suspends(n->u.slice.lower) || ev_node_suspends(n->u.slice.upper) || ev_node_suspends(n->u.slice.step);
    case EV_N_CALL:
        if (ev_node_suspends(n->u.call.callee)) return 1;
        for (int i = 0; i < n->u.call.nargs; i++) if (ev_node_suspends(n->u.call.args[i].val)) return 1;
        return 0;
    case EV_N_LIST: case EV_N_TUPLE: case EV_N_SET: case EV_N_SUITE: case EV_N_DEL:
        for (int i = 0; i < n->u.seq.len; i++) if (ev_node_suspends(n->u.seq.items[i])) return 1;
        return 0;
    case EV_N_DICT:
        for (int i = 0; i < n->u.dict.len; i++) {
            if (ev_node_suspends(n->u.dict.entries[i].key) || ev_node_suspends(n->u.dict.entries[i].val)) return 1;
        }
        return 0;
    case EV_N_JOINED_STR:
        for (int i = 0; i < n->u.fstr.len; i++) {
            if (n->u.fstr.parts[i].is_expr &&
                (ev_node_suspends(n->u.fstr.parts[i].expr) || ev_node_suspends(n->u.fstr.parts[i].spec))) return 1;
        }
        return 0;
    case EV_N_LISTCOMP: case EV_N_SETCOMP: case EV_N_DICTCOMP:
        if (n->u.comp.is_async || ev_node_suspends(n->u.comp.elt) || ev_node_suspends(n->u.comp.val)) return 1;
        for (int i = 0; i < n->u.comp.nclauses; i++) {
            if (ev_node_suspends(n->u.comp.clauses[i].iter)) return 1;
            for (int j = 0; j < n->u.comp.clauses[i].nifs; j++) if (ev_node_suspends(n->u.comp.clauses[i].ifs[j])) return 1;
        }
        return 0;
    case EV_N_ASSIGN:
        if (ev_node_suspends(n->u.assign.val)) return 1;
        for (int i = 0; i < n->u.assign.ntargets; i++) if (ev_node_suspends(n->u.assign.targets[i])) return 1;
        return 0;
    case EV_N_AUGASSIGN:
        return ev_node_suspends(n->u.aug.target) || ev_node_suspends(n->u.aug.val);
    case EV_N_ANNASSIGN:
        return ev_node_suspends(n->u.ann.val) || ev_node_suspends(n->u.ann.ann);
    default:
        return 0;
    }
}

static void ev_bc_compile_expr(EvBCBuilder *B, EvNode *n);
static void ev_bc_compile_stmt(EvBCBuilder *B, EvNode *n);
static void ev_bc_compile_suite(EvBCBuilder *B, EvNode *suite);

static void ev_bc_compile_index(EvBCBuilder *B, EvNode *idx)
{
    if (idx->kind == EV_N_SLICE) {
        if (idx->u.slice.lower) ev_bc_compile_expr(B, idx->u.slice.lower);
        else ev_bc_emit(B, EV_OP_PUSH_NONE, 0, 0);
        if (idx->u.slice.upper) ev_bc_compile_expr(B, idx->u.slice.upper);
        else ev_bc_emit(B, EV_OP_PUSH_NONE, 0, 0);
        if (idx->u.slice.step) ev_bc_compile_expr(B, idx->u.slice.step);
        else ev_bc_emit(B, EV_OP_PUSH_NONE, 0, 0);
        ev_bc_emit(B, EV_OP_BUILD_SLICE, 0, 0);
        return;
    }
    if (idx->kind == EV_N_TUPLE) {
        for (int i = 0; i < idx->u.seq.len; i++) ev_bc_compile_index(B, idx->u.seq.items[i]);
        ev_bc_emit(B, EV_OP_BUILD_TUPLE, idx->u.seq.len, 0);
        return;
    }
    ev_bc_compile_expr(B, idx);
}

static void ev_bc_compile_comp_clause(EvBCBuilder *B, EvNode *n, int cidx, int accum_depth)
{
    EvCompClause *cl = &n->u.comp.clauses[cidx];
    if (cl->is_async) {
        if (cidx > 0) ev_bc_compile_expr(B, cl->iter);
        ev_bc_emit(B, EV_OP_AITER, 0, 0);
        int loop_top = B->bc->len;
        int j_catch = ev_bc_emit(B, EV_OP_PUSH_TRY, 0, 0);
        ev_bc_emit(B, EV_OP_ANEXT, 0, 0);
        ev_bc_emit(B, EV_OP_START_AWAIT, 0, 0);
        ev_bc_emit(B, EV_OP_STEP_SUBITER, 0, 0);
        ev_bc_emit(B, EV_OP_POP_BLOCK, 0, 0);
        ev_bc_emit(B, EV_OP_ASSIGN_TARGET, ev_bc_add_node(B, cl->target), 0);
        int *skip_jumps = cl->nifs > 0 ? (int *)rt_alloc_atomic((size_t)cl->nifs * sizeof(int)) : NULL;
        for (int j = 0; j < cl->nifs; j++) {
            ev_bc_compile_expr(B, cl->ifs[j]);
            skip_jumps[j] = ev_bc_emit(B, EV_OP_JUMP_IF_FALSE, 0, 0);
        }
        if (cidx + 1 < n->u.comp.nclauses) {
            ev_bc_compile_comp_clause(B, n, cidx + 1, accum_depth + 1);
        } else if (n->kind == EV_N_LISTCOMP) {
            ev_bc_compile_expr(B, n->u.comp.elt);
            ev_bc_emit(B, EV_OP_LIST_APPEND, accum_depth + 2, 0);
        } else if (n->kind == EV_N_SETCOMP) {
            ev_bc_compile_expr(B, n->u.comp.elt);
            ev_bc_emit(B, EV_OP_SET_ADD, accum_depth + 2, 0);
        } else if (n->kind == EV_N_DICTCOMP) {
            ev_bc_compile_expr(B, n->u.comp.elt);
            ev_bc_compile_expr(B, n->u.comp.val);
            ev_bc_emit(B, EV_OP_DICT_SET, accum_depth + 3, 0);
        }
        for (int j = 0; j < cl->nifs; j++) ev_bc_patch(B, skip_jumps[j], B->bc->len);
        ev_bc_emit(B, EV_OP_JUMP, loop_top, 0);
        ev_bc_patch(B, j_catch, B->bc->len);
        ev_bc_emit(B, EV_OP_DUP, 0, 0);
        ev_bc_emit(B, EV_OP_PUSH_EXC_CLS, 0, 0);
        ev_bc_emit(B, EV_OP_EXC_MATCH, 0, 0);
        int j_rethrow = ev_bc_emit(B, EV_OP_JUMP_IF_FALSE, 0, 0);
        ev_bc_emit(B, EV_OP_POP, 0, 0);
        ev_bc_emit(B, EV_OP_POP, 0, 0);
        int j_done = ev_bc_emit(B, EV_OP_JUMP, 0, 0);
        ev_bc_patch(B, j_rethrow, B->bc->len);
        ev_bc_emit(B, EV_OP_RAISE_TOP_AGAIN, 0, 0);
        ev_bc_patch(B, j_done, B->bc->len);
    } else {
        if (cidx > 0) ev_bc_compile_expr(B, cl->iter);
        ev_bc_emit(B, EV_OP_GET_ITER, 0, 0);
        int loop_top = B->bc->len;
        int j_end = ev_bc_emit(B, EV_OP_FOR_ITER, 0, 0);
        ev_bc_emit(B, EV_OP_ASSIGN_TARGET, ev_bc_add_node(B, cl->target), 0);
        int *skip_jumps = cl->nifs > 0 ? (int *)rt_alloc_atomic((size_t)cl->nifs * sizeof(int)) : NULL;
        for (int j = 0; j < cl->nifs; j++) {
            ev_bc_compile_expr(B, cl->ifs[j]);
            skip_jumps[j] = ev_bc_emit(B, EV_OP_JUMP_IF_FALSE, 0, 0);
        }
        if (cidx + 1 < n->u.comp.nclauses) {
            ev_bc_compile_comp_clause(B, n, cidx + 1, accum_depth);
        } else if (n->kind == EV_N_LISTCOMP) {
            ev_bc_compile_expr(B, n->u.comp.elt);
            ev_bc_emit(B, EV_OP_LIST_APPEND, accum_depth + 1, 0);
        } else if (n->kind == EV_N_SETCOMP) {
            ev_bc_compile_expr(B, n->u.comp.elt);
            ev_bc_emit(B, EV_OP_SET_ADD, accum_depth + 1, 0);
        } else if (n->kind == EV_N_DICTCOMP) {
            ev_bc_compile_expr(B, n->u.comp.elt);
            ev_bc_compile_expr(B, n->u.comp.val);
            ev_bc_emit(B, EV_OP_DICT_SET, accum_depth + 2, 0);
        }
        for (int j = 0; j < cl->nifs; j++) ev_bc_patch(B, skip_jumps[j], B->bc->len);
        ev_bc_emit(B, EV_OP_JUMP, loop_top, 0);
        ev_bc_patch(B, j_end, B->bc->len);
    }
}

static void ev_bc_compile_expr(EvBCBuilder *B, EvNode *n)
{
    if (!n) {
        ev_bc_emit(B, EV_OP_PUSH_NONE, 0, 0);
        return;
    }
    if (!ev_node_suspends(n)) {
        ev_bc_emit(B, EV_OP_EVAL_EXPR, ev_bc_add_node(B, n), 0);
        return;
    }
    switch (n->kind) {
    case EV_N_YIELD:
        if (n->u.op.a) ev_bc_compile_expr(B, n->u.op.a);
        else ev_bc_emit(B, EV_OP_PUSH_NONE, 0, 0);
        ev_bc_emit(B, (B->bc->is_async && B->bc->is_gen) ? EV_OP_YIELD_AGEN : EV_OP_YIELD, 0, 0);
        return;
    case EV_N_YIELD_FROM:
        ev_bc_compile_expr(B, n->u.op.a);
        ev_bc_emit(B, EV_OP_START_YIELD_FROM, 0, 0);
        ev_bc_emit(B, EV_OP_STEP_SUBITER, 0, 0);
        return;
    case EV_N_AWAIT:
        ev_bc_compile_expr(B, n->u.op.a);
        ev_bc_emit(B, EV_OP_START_AWAIT, 0, 0);
        ev_bc_emit(B, EV_OP_STEP_SUBITER, 0, 0);
        return;
    case EV_N_UNARY:
        ev_bc_compile_expr(B, n->u.op.a);
        ev_bc_emit(B, EV_OP_UNARY, (int)n->u.op.op, 0);
        return;
    case EV_N_BINOP:
        ev_bc_compile_expr(B, n->u.op.a);
        ev_bc_compile_expr(B, n->u.op.b);
        ev_bc_emit(B, EV_OP_BINOP, (int)n->u.op.op, 0);
        return;
    case EV_N_BOOLOP: {
        ev_bc_compile_expr(B, n->u.op.a);
        int j = ev_bc_emit(B, n->u.op.op == EV_OP_AND ? EV_OP_JUMP_IF_FALSE_OR_POP : EV_OP_JUMP_IF_TRUE_OR_POP, 0, 0);
        ev_bc_compile_expr(B, n->u.op.b);
        ev_bc_patch(B, j, B->bc->len);
        return;
    }
    case EV_N_COMPARE: {
        ev_bc_compile_expr(B, n->u.cmp.left);
        int ncmp = n->u.cmp.len;
        int *fail_js = ncmp > 1 ? (int *)rt_alloc_atomic((size_t)(ncmp - 1) * sizeof(int)) : NULL;
        for (int i = 0; i < ncmp; i++) {
            ev_bc_compile_expr(B, n->u.cmp.comparators[i]);
            if (i + 1 < ncmp) {
                ev_bc_emit(B, EV_OP_DUP, 0, 0);
                ev_bc_emit(B, EV_OP_ROT3, 0, 0);
                ev_bc_emit(B, EV_OP_CMP, (int)n->u.cmp.ops[i], 0);
                fail_js[i] = ev_bc_emit(B, EV_OP_JUMP_IF_FALSE, 0, 0);
            } else {
                ev_bc_emit(B, EV_OP_CMP, (int)n->u.cmp.ops[i], 0);
            }
        }
        if (ncmp > 1) {
            int j_end = ev_bc_emit(B, EV_OP_JUMP, 0, 0);
            int fail_ip = B->bc->len;
            for (int i = 0; i < ncmp - 1; i++) ev_bc_patch(B, fail_js[i], fail_ip);
            ev_bc_emit(B, EV_OP_POP, 0, 0);
            ev_bc_emit(B, EV_OP_PUSH_BOOL, 0, 0);
            ev_bc_patch(B, j_end, B->bc->len);
        }
        return;
    }
    case EV_N_IFEXP: {
        ev_bc_compile_expr(B, n->u.ifexp.cond);
        int j_else = ev_bc_emit(B, EV_OP_JUMP_IF_FALSE, 0, 0);
        ev_bc_compile_expr(B, n->u.ifexp.body);
        int j_end = ev_bc_emit(B, EV_OP_JUMP, 0, 0);
        ev_bc_patch(B, j_else, B->bc->len);
        ev_bc_compile_expr(B, n->u.ifexp.orelse);
        ev_bc_patch(B, j_end, B->bc->len);
        return;
    }
    case EV_N_WALRUS:
        ev_bc_compile_expr(B, n->u.walrus.val);
        ev_bc_emit(B, EV_OP_STORE_NAME, ev_bc_add_node(B, n->u.walrus.target), 0);
        return;
    case EV_N_ATTR:
        ev_bc_compile_expr(B, n->u.attr.obj);
        ev_bc_emit(B, EV_OP_GETATTR, ev_bc_add_name(B, n->u.attr.nm ? n->u.attr.nm : rt_name_c(n->u.attr.attr)), 0);
        return;
    case EV_N_SUBSCRIPT:
        ev_bc_compile_expr(B, n->u.sub.obj);
        if (n->u.sub.idx->kind == EV_N_SLICE) {
            EvNode *sl = n->u.sub.idx;
            if (sl->u.slice.lower) ev_bc_compile_expr(B, sl->u.slice.lower); else ev_bc_emit(B, EV_OP_PUSH_NONE, 0, 0);
            if (sl->u.slice.upper) ev_bc_compile_expr(B, sl->u.slice.upper); else ev_bc_emit(B, EV_OP_PUSH_NONE, 0, 0);
            if (sl->u.slice.step) ev_bc_compile_expr(B, sl->u.slice.step); else ev_bc_emit(B, EV_OP_PUSH_NONE, 0, 0);
            ev_bc_emit(B, EV_OP_SLICE_GET, 0, 0);
        } else {
            ev_bc_compile_index(B, n->u.sub.idx);
            ev_bc_emit(B, EV_OP_GETITEM, 0, 0);
        }
        return;
    case EV_N_LIST:
    case EV_N_TUPLE: {
        int has_star = 0;
        for (int i = 0; i < n->u.seq.len; i++) if (n->u.seq.items[i]->kind == EV_N_STARRED) { has_star = 1; break; }
        if (!has_star) {
            for (int i = 0; i < n->u.seq.len; i++) ev_bc_compile_expr(B, n->u.seq.items[i]);
            ev_bc_emit(B, n->kind == EV_N_LIST ? EV_OP_BUILD_LIST : EV_OP_BUILD_TUPLE, n->u.seq.len, 0);
        } else {
            ev_bc_emit(B, EV_OP_BUILD_LIST, 0, 0);
            for (int i = 0; i < n->u.seq.len; i++) {
                EvNode *it = n->u.seq.items[i];
                if (it->kind == EV_N_STARRED) {
                    ev_bc_compile_expr(B, it->u.op.a);
                    ev_bc_emit(B, EV_OP_LIST_EXTEND, 1, 0);
                } else {
                    ev_bc_compile_expr(B, it);
                    ev_bc_emit(B, EV_OP_LIST_APPEND, 1, 0);
                }
            }
            if (n->kind == EV_N_TUPLE) ev_bc_emit(B, EV_OP_BUILD_TUPLE, -1, 0);
        }
        return;
    }
    case EV_N_SET:
        ev_bc_emit(B, EV_OP_BUILD_SET, 0, 0);
        for (int i = 0; i < n->u.seq.len; i++) {
            EvNode *it = n->u.seq.items[i];
            if (it->kind == EV_N_STARRED) {
                ev_bc_compile_expr(B, it->u.op.a);
                ev_bc_emit(B, EV_OP_SET_ADD, -1, 0);
            } else {
                ev_bc_compile_expr(B, it);
                ev_bc_emit(B, EV_OP_SET_ADD, 1, 0);
            }
        }
        return;
    case EV_N_DICT:
        ev_bc_emit(B, EV_OP_BUILD_DICT, 0, 0);
        for (int i = 0; i < n->u.dict.len; i++) {
            EvDictEntry e = n->u.dict.entries[i];
            if (!e.key) {
                ev_bc_compile_expr(B, e.val);
                ev_bc_emit(B, EV_OP_DICT_UPDATE, 1, 0);
            } else {
                ev_bc_compile_expr(B, e.key);
                ev_bc_compile_expr(B, e.val);
                ev_bc_emit(B, EV_OP_DICT_SET, 2, 0);
            }
        }
        return;
    case EV_N_JOINED_STR: {
        int count = 0;
        for (int i = 0; i < n->u.fstr.len; i++) {
            EvFStrPart *p = &n->u.fstr.parts[i];
            if (!p->is_expr) {
                ev_bc_emit(B, EV_OP_PUSH_STR_LIT, ev_bc_add_str(B, p->lit.p, (size_t)p->lit.len), 0);
                count++;
                continue;
            }
            if (p->debug_prefix) {
                ev_bc_emit(B, EV_OP_PUSH_STR_LIT, ev_bc_add_str(B, p->debug_prefix, p->debug_len), 0);
                count++;
            }
            ev_bc_compile_expr(B, p->expr);
            if (p->spec) ev_bc_compile_expr(B, p->spec);
            ev_bc_emit(B, EV_OP_FORMAT_VAL, p->conv, p->spec ? 1 : 0);
            count++;
        }
        ev_bc_emit(B, EV_OP_STR_JOIN, count, 0);
        return;
    }
    case EV_N_CALL: {
        ev_bc_compile_expr(B, n->u.call.callee);
        ev_bc_emit(B, EV_OP_BUILD_LIST, 0, 0);
        int has_kw = 0;
        for (int i = 0; i < n->u.call.nargs; i++) {
            if (n->u.call.args[i].kw || n->u.call.args[i].is_dblstar) { has_kw = 1; break; }
        }
        if (has_kw) ev_bc_emit(B, EV_OP_BUILD_DICT, 0, 0);
        else ev_bc_emit(B, EV_OP_PUSH_NONE, 0, 0);
        for (int i = 0; i < n->u.call.nargs; i++) {
            EvCallArg a = n->u.call.args[i];
            ev_bc_compile_expr(B, a.val);
            if (a.kw) {
                ev_bc_emit(B, EV_OP_CALL_KW_SET, ev_bc_add_str(B, a.kw, strlen(a.kw)), 0);
            } else if (a.is_dblstar) {
                ev_bc_emit(B, EV_OP_CALL_KW_MERGE, 0, 0);
            } else if (a.is_star) {
                ev_bc_emit(B, EV_OP_CALL_STAR_EXTEND, 2, 0);
            } else {
                ev_bc_emit(B, EV_OP_LIST_APPEND, 2, 0);
            }
        }
        ev_bc_emit(B, EV_OP_CALL_EX, 0, 0);
        return;
    }
    case EV_N_LISTCOMP:
    case EV_N_SETCOMP:
    case EV_N_DICTCOMP: {
        ev_bc_compile_expr(B, n->u.comp.clauses[0].iter);
        ev_bc_emit(B, EV_OP_COMP_PUSH_FRAME, ev_bc_add_node(B, n), 0);
        if (n->kind == EV_N_LISTCOMP) ev_bc_emit(B, EV_OP_BUILD_LIST, 0, 0);
        else if (n->kind == EV_N_SETCOMP) ev_bc_emit(B, EV_OP_BUILD_SET, 0, 0);
        else ev_bc_emit(B, EV_OP_BUILD_DICT, 0, 0);
        ev_bc_emit(B, EV_OP_ROT2, 0, 0);
        ev_bc_compile_comp_clause(B, n, 0, 0);
        ev_bc_emit(B, EV_OP_COMP_POP_FRAME, 0, 0);
        return;
    }
    default:
        ev_bc_emit(B, EV_OP_EVAL_EXPR, ev_bc_add_node(B, n), 0);
        return;
    }
}

static void ev_bc_compile_with_step(EvBCBuilder *B, EvWithItem *items, int idx, int nitems, EvNode *body, int is_async)
{
    if (idx >= nitems) {
        ev_bc_compile_suite(B, body);
        return;
    }
    ev_bc_compile_expr(B, items[idx].ctx);
    ev_bc_emit(B, EV_OP_DUP, 0, 0);
    if (is_async) {
        ev_bc_emit(B, EV_OP_WITH_AENTER, 0, 0);
        ev_bc_emit(B, EV_OP_START_AWAIT, 0, 0);
        ev_bc_emit(B, EV_OP_STEP_SUBITER, 0, 0);
    } else {
        ev_bc_emit(B, EV_OP_WITH_ENTER, 0, 0);
    }
    ev_bc_emit(B, EV_OP_ROT2, 0, 0);
    int push_w = ev_bc_emit(B, EV_OP_PUSH_WITH, 0, 0);
    if (items[idx].target) {
        ev_bc_emit(B, EV_OP_ASSIGN_TARGET, ev_bc_add_node(B, items[idx].target), 0);
    } else {
        ev_bc_emit(B, EV_OP_POP, 0, 0);
    }
    ev_bc_compile_with_step(B, items, idx + 1, nitems, body, is_async);
    ev_bc_emit(B, EV_OP_WITH_LEAVE_NORMAL, 0, 0);
    int norm_ip = B->bc->len;
    if (is_async) {
        ev_bc_emit(B, EV_OP_WITH_AEXIT_NONE, 0, 0);
        ev_bc_emit(B, EV_OP_START_AWAIT, 0, 0);
        ev_bc_emit(B, EV_OP_STEP_SUBITER, 0, 0);
        ev_bc_emit(B, EV_OP_POP, 0, 0);
    } else {
        ev_bc_emit(B, EV_OP_WITH_EXIT_NONE, 0, 0);
    }
    ev_bc_emit(B, EV_OP_END_FINALLY, 0, 0);
    int j_after = ev_bc_emit(B, EV_OP_JUMP, 0, 0);

    int exc_ip = B->bc->len;
    if (is_async) {
        ev_bc_emit(B, EV_OP_WITH_AEXIT_EXC, 0, 0);
        ev_bc_emit(B, EV_OP_START_AWAIT, 0, 0);
        ev_bc_emit(B, EV_OP_STEP_SUBITER, 0, 0);
    } else {
        ev_bc_emit(B, EV_OP_WITH_EXIT_EXC, 0, 0);
    }
    int j_nosupp = ev_bc_emit(B, EV_OP_JUMP_IF_FALSE, 0, 0);
    ev_bc_emit(B, EV_OP_POP, 0, 0);
    int j_after2 = ev_bc_emit(B, EV_OP_JUMP, 0, 0);
    ev_bc_patch(B, j_nosupp, B->bc->len);
    ev_bc_emit(B, EV_OP_RAISE_TOP_AGAIN, 0, 0);

    int after_ip = B->bc->len;
    B->bc->code[push_w].arg = exc_ip;
    B->bc->code[push_w].arg2 = norm_ip;
    ev_bc_patch(B, j_after, after_ip);
    ev_bc_patch(B, j_after2, after_ip);
}

static void ev_bc_compile_stmt(EvBCBuilder *B, EvNode *n)
{
    if (!n) return;
    switch (n->kind) {
    case EV_N_PASS:
    case EV_N_GLOBAL:
    case EV_N_NONLOCAL:
        return;
    case EV_N_SUITE:
        ev_bc_compile_suite(B, n);
        return;
    case EV_N_EXPR_STMT:
        ev_bc_compile_expr(B, n->u.op.a);
        ev_bc_emit(B, EV_OP_POP, 0, 0);
        return;
    case EV_N_RETURN:
        if (n->u.op.a) ev_bc_compile_expr(B, n->u.op.a);
        else ev_bc_emit(B, EV_OP_PUSH_NONE, 0, 0);
        ev_bc_emit(B, EV_OP_RETURN, 0, 0);
        return;
    case EV_N_BREAK: {
        EvBCLoop *L = &B->loops[B->nloops - 1];
        int j = ev_bc_emit(B, EV_OP_UNWIND_JUMP, 0, (L->loop_depth - 1) | (1 << 30));
        ev_bc_add_break_patch(B, j);
        return;
    }
    case EV_N_CONTINUE: {
        EvBCLoop *L = &B->loops[B->nloops - 1];
        ev_bc_emit(B, EV_OP_UNWIND_JUMP, L->cont_ip, L->loop_depth);
        return;
    }
    case EV_N_RAISE:
        if (!n->u.op.a) {
            ev_bc_emit(B, EV_OP_RAISE, 0, 0);
        } else if (n->u.op.b) {
            ev_bc_compile_expr(B, n->u.op.a);
            ev_bc_compile_expr(B, n->u.op.b);
            ev_bc_emit(B, EV_OP_RAISE, 2, 0);
        } else {
            ev_bc_compile_expr(B, n->u.op.a);
            ev_bc_emit(B, EV_OP_RAISE, 1, 0);
        }
        return;
    case EV_N_ASSERT: {
        ev_bc_compile_expr(B, n->u.op.a);
        int j_ok = ev_bc_emit(B, EV_OP_JUMP_IF_TRUE, 0, 0);
        if (n->u.op.b) {
            ev_bc_compile_expr(B, n->u.op.b);
            ev_bc_emit(B, EV_OP_ASSERT_FAIL, 1, 0);
        } else {
            ev_bc_emit(B, EV_OP_ASSERT_FAIL, 0, 0);
        }
        ev_bc_patch(B, j_ok, B->bc->len);
        return;
    }
    case EV_N_ASSIGN:
        if (!ev_node_suspends(n)) {
            ev_bc_emit(B, EV_OP_EXEC_STMT, ev_bc_add_node(B, n), 0);
            return;
        }
        ev_bc_compile_expr(B, n->u.assign.val);
        for (int i = 0; i < n->u.assign.ntargets; i++) {
            if (i + 1 < n->u.assign.ntargets) ev_bc_emit(B, EV_OP_DUP, 0, 0);
            ev_bc_emit(B, EV_OP_ASSIGN_TARGET, ev_bc_add_node(B, n->u.assign.targets[i]), 0);
        }
        return;
    case EV_N_AUGASSIGN: {
        if (!ev_node_suspends(n)) {
            ev_bc_emit(B, EV_OP_EXEC_STMT, ev_bc_add_node(B, n), 0);
            return;
        }
        EvNode *t = n->u.aug.target;
        if (t->kind == EV_N_NAME) {
            ev_bc_emit(B, EV_OP_LOAD_NAME, ev_bc_add_node(B, t), 0);
            ev_bc_compile_expr(B, n->u.aug.val);
            ev_bc_emit(B, EV_OP_AUGOP, (int)n->u.aug.op, 0);
            ev_bc_emit(B, EV_OP_STORE_NAME, ev_bc_add_node(B, t), 0);
            ev_bc_emit(B, EV_OP_POP, 0, 0);
        } else if (t->kind == EV_N_ATTR) {
            int an = ev_bc_add_name(B, t->u.attr.nm ? t->u.attr.nm : rt_name_c(t->u.attr.attr));
            ev_bc_compile_expr(B, t->u.attr.obj);
            ev_bc_emit(B, EV_OP_DUP, 0, 0);
            ev_bc_emit(B, EV_OP_GETATTR, an, 0);
            ev_bc_compile_expr(B, n->u.aug.val);
            ev_bc_emit(B, EV_OP_AUGOP, (int)n->u.aug.op, 0);
            ev_bc_emit(B, EV_OP_SETATTR, an, 0);
        } else if (t->kind == EV_N_SUBSCRIPT) {
            ev_bc_compile_expr(B, t->u.sub.obj);
            ev_bc_compile_index(B, t->u.sub.idx);
            ev_bc_emit(B, EV_OP_DUP2, 0, 0);
            ev_bc_emit(B, EV_OP_GETITEM, 0, 0);
            ev_bc_compile_expr(B, n->u.aug.val);
            ev_bc_emit(B, EV_OP_AUGOP, (int)n->u.aug.op, 0);
            ev_bc_emit(B, EV_OP_SETITEM, 0, 0);
        }
        return;
    }
    case EV_N_ANNASSIGN:
        if (!ev_node_suspends(n)) {
            ev_bc_emit(B, EV_OP_EXEC_STMT, ev_bc_add_node(B, n), 0);
            return;
        }
        if (n->u.ann.val) {
            ev_bc_compile_expr(B, n->u.ann.val);
            ev_bc_emit(B, EV_OP_ASSIGN_TARGET, ev_bc_add_node(B, n->u.ann.target), 0);
        }
        return;
    case EV_N_IF: {
        ev_bc_compile_expr(B, n->u.ifstmt.test);
        int j_else = ev_bc_emit(B, EV_OP_JUMP_IF_FALSE, 0, 0);
        ev_bc_compile_suite(B, n->u.ifstmt.body);
        if (n->u.ifstmt.orelse) {
            int j_end = ev_bc_emit(B, EV_OP_JUMP, 0, 0);
            ev_bc_patch(B, j_else, B->bc->len);
            ev_bc_compile_suite(B, n->u.ifstmt.orelse);
            ev_bc_patch(B, j_end, B->bc->len);
        } else {
            ev_bc_patch(B, j_else, B->bc->len);
        }
        return;
    }
    case EV_N_WHILE: {
        ev_bc_emit(B, EV_OP_PUSH_LOOP, 0, 0);
        int loop_top = B->bc->len;
        ev_bc_push_loop_ctx(B, loop_top);
        ev_bc_compile_expr(B, n->u.ifstmt.test);
        int j_done = ev_bc_emit(B, EV_OP_JUMP_IF_FALSE, 0, 0);
        ev_bc_compile_suite(B, n->u.ifstmt.body);
        ev_bc_emit(B, EV_OP_JUMP, loop_top, 0);
        ev_bc_patch(B, j_done, B->bc->len);
        ev_bc_emit(B, EV_OP_POP_BLOCK, 0, 0);
        if (n->u.ifstmt.orelse) ev_bc_compile_suite(B, n->u.ifstmt.orelse);
        ev_bc_pop_loop_ctx(B, B->bc->len);
        return;
    }
    case EV_N_FOR: {
        ev_bc_compile_expr(B, n->u.forstmt.iter);
        ev_bc_emit(B, EV_OP_GET_ITER, 0, 0);
        ev_bc_emit(B, EV_OP_PUSH_LOOP, 1, 0);
        int loop_top = B->bc->len;
        ev_bc_push_loop_ctx(B, loop_top);
        int j_done = ev_bc_emit(B, EV_OP_FOR_ITER, 0, 0);
        ev_bc_emit(B, EV_OP_ASSIGN_TARGET, ev_bc_add_node(B, n->u.forstmt.target), 0);
        ev_bc_compile_suite(B, n->u.forstmt.body);
        ev_bc_emit(B, EV_OP_JUMP, loop_top, 0);
        ev_bc_patch(B, j_done, B->bc->len);
        ev_bc_emit(B, EV_OP_POP_BLOCK, 0, 0);
        if (n->u.forstmt.orelse) ev_bc_compile_suite(B, n->u.forstmt.orelse);
        ev_bc_pop_loop_ctx(B, B->bc->len);
        return;
    }
    case EV_N_ASYNC_FOR: {
        ev_bc_compile_expr(B, n->u.forstmt.iter);
        ev_bc_emit(B, EV_OP_AITER, 0, 0);
        ev_bc_emit(B, EV_OP_PUSH_LOOP, 0, 1);
        int loop_top = B->bc->len;
        ev_bc_push_loop_ctx(B, loop_top);
        int j_catch = ev_bc_emit(B, EV_OP_PUSH_TRY, 0, 0);
        ev_bc_emit(B, EV_OP_ANEXT, 0, 0);
        ev_bc_emit(B, EV_OP_START_AWAIT, 0, 0);
        ev_bc_emit(B, EV_OP_STEP_SUBITER, 0, 0);
        ev_bc_emit(B, EV_OP_POP_BLOCK, 0, 0);
        ev_bc_emit(B, EV_OP_ASSIGN_TARGET, ev_bc_add_node(B, n->u.forstmt.target), 0);
        ev_bc_compile_suite(B, n->u.forstmt.body);
        ev_bc_emit(B, EV_OP_JUMP, loop_top, 0);
        ev_bc_patch(B, j_catch, B->bc->len);
        ev_bc_emit(B, EV_OP_DUP, 0, 0);
        ev_bc_emit(B, EV_OP_PUSH_EXC_CLS, 0, 0);
        ev_bc_emit(B, EV_OP_EXC_MATCH, 0, 0);
        int j_rethrow = ev_bc_emit(B, EV_OP_JUMP_IF_FALSE, 0, 0);
        ev_bc_emit(B, EV_OP_POP, 0, 0);
        ev_bc_emit(B, EV_OP_POP_BLOCK, 0, 0);
        if (n->u.forstmt.orelse) ev_bc_compile_suite(B, n->u.forstmt.orelse);
        int j_end = ev_bc_emit(B, EV_OP_JUMP, 0, 0);
        ev_bc_patch(B, j_rethrow, B->bc->len);
        ev_bc_emit(B, EV_OP_RAISE_TOP_AGAIN, 0, 0);
        ev_bc_patch(B, j_end, B->bc->len);
        ev_bc_pop_loop_ctx(B, B->bc->len);
        return;
    }
    case EV_N_TRY: {
        int p_fin = -1;
        if (n->u.trystmt.finalbody) p_fin = ev_bc_emit(B, EV_OP_PUSH_FINALLY, 0, 0);
        int p_try = -1;
        if (n->u.trystmt.nhandlers > 0) p_try = ev_bc_emit(B, EV_OP_PUSH_TRY, 0, 0);
        ev_bc_compile_suite(B, n->u.trystmt.body);
        if (n->u.trystmt.nhandlers > 0) {
            ev_bc_emit(B, EV_OP_POP_BLOCK, 0, 0);
            if (n->u.trystmt.orelse) ev_bc_compile_suite(B, n->u.trystmt.orelse);
            int j_after_h = ev_bc_emit(B, EV_OP_JUMP, 0, 0);
            ev_bc_patch(B, p_try, B->bc->len);
            int *end_js = (int *)rt_alloc_atomic((size_t)n->u.trystmt.nhandlers * sizeof(int));
            for (int i = 0; i < n->u.trystmt.nhandlers; i++) {
                EvHandler *h = &n->u.trystmt.handlers[i];
                int j_next = -1;
                if (h->type) {
                    ev_bc_emit(B, EV_OP_DUP, 0, 0);
                    ev_bc_compile_expr(B, h->type);
                    ev_bc_emit(B, EV_OP_EXC_MATCH, 0, 0);
                    j_next = ev_bc_emit(B, EV_OP_JUMP_IF_FALSE, 0, 0);
                }
                int del_idx = h->name_node ? ev_bc_add_node(B, h->name_node) : -1;
                ev_bc_emit(B, EV_OP_ENTER_HANDLER, del_idx, 0);
                if (h->name_node) ev_bc_emit(B, EV_OP_STORE_NAME, del_idx, 0);
                ev_bc_emit(B, EV_OP_POP, 0, 0);
                ev_bc_compile_suite(B, h->body);
                ev_bc_emit(B, EV_OP_EXIT_HANDLER, 0, 0);
                end_js[i] = ev_bc_emit(B, EV_OP_JUMP, 0, 0);
                if (j_next >= 0) ev_bc_patch(B, j_next, B->bc->len);
            }
            ev_bc_emit(B, EV_OP_RAISE_TOP_AGAIN, 0, 0);
            int after_h = B->bc->len;
            ev_bc_patch(B, j_after_h, after_h);
            for (int i = 0; i < n->u.trystmt.nhandlers; i++) ev_bc_patch(B, end_js[i], after_h);
        }
        if (n->u.trystmt.finalbody) {
            ev_bc_emit(B, EV_OP_FINALLY_ENTER_NORMAL, 0, 0);
            ev_bc_patch(B, p_fin, B->bc->len);
            ev_bc_compile_suite(B, n->u.trystmt.finalbody);
            ev_bc_emit(B, EV_OP_END_FINALLY, 0, 0);
        }
        return;
    }
    case EV_N_WITH:
        ev_bc_compile_with_step(B, n->u.withstmt.items, 0, n->u.withstmt.nitems, n->u.withstmt.body, 0);
        return;
    case EV_N_ASYNC_WITH:
        ev_bc_compile_with_step(B, n->u.withstmt.items, 0, n->u.withstmt.nitems, n->u.withstmt.body, 1);
        return;
    case EV_N_MATCH: {
        ev_bc_compile_expr(B, n->u.matchstmt.subject);
        int nc = n->u.matchstmt.ncases;
        int *end_js = nc > 0 ? (int *)rt_alloc_atomic((size_t)nc * sizeof(int)) : NULL;
        for (int i = 0; i < nc; i++) {
            EvMatchCase *mc = &n->u.matchstmt.cases[i];
            ev_bc_emit(B, EV_OP_MATCH_PAT, ev_bc_add_pat(B, mc->pat), 0);
            int j_next1 = ev_bc_emit(B, EV_OP_JUMP_IF_FALSE, 0, 0);
            int j_next2 = -1;
            if (mc->guard) {
                ev_bc_compile_expr(B, mc->guard);
                j_next2 = ev_bc_emit(B, EV_OP_JUMP_IF_FALSE, 0, 0);
            }
            ev_bc_emit(B, EV_OP_POP, 0, 0);
            ev_bc_compile_suite(B, mc->body);
            end_js[i] = ev_bc_emit(B, EV_OP_JUMP, 0, 0);
            int next_ip = B->bc->len;
            ev_bc_patch(B, j_next1, next_ip);
            if (j_next2 >= 0) ev_bc_patch(B, j_next2, next_ip);
        }
        ev_bc_emit(B, EV_OP_POP, 0, 0);
        int after_ip = B->bc->len;
        for (int i = 0; i < nc; i++) ev_bc_patch(B, end_js[i], after_ip);
        return;
    }
    default:
        ev_bc_emit(B, EV_OP_EXEC_STMT, ev_bc_add_node(B, n), 0);
        return;
    }
}

static void ev_bc_compile_suite(EvBCBuilder *B, EvNode *suite)
{
    if (!suite) return;
    if (suite->kind != EV_N_SUITE) {
        ev_bc_compile_stmt(B, suite);
        return;
    }
    for (int i = 0; i < suite->u.seq.len; i++) {
        ev_bc_compile_stmt(B, suite->u.seq.items[i]);
    }
}

static EvBC *ev_bc_compile_func(EvNode *fn)
{
    EvBC *bc = (EvBC *)rt_alloc(sizeof *bc);
    memset(bc, 0, sizeof *bc);
    bc->is_async = fn->u.func.scope->is_async;
    bc->is_gen = fn->u.func.scope->is_gen;
    EvBCBuilder B;
    memset(&B, 0, sizeof B);
    B.bc = bc;
    if (fn->u.func.is_lambda) {
        ev_bc_compile_expr(&B, fn->u.func.body);
        ev_bc_emit(&B, EV_OP_RETURN, 0, 0);
    } else {
        ev_bc_compile_suite(&B, fn->u.func.body);
        ev_bc_emit(&B, EV_OP_PUSH_NONE, 0, 0);
        ev_bc_emit(&B, EV_OP_RETURN, 0, 0);
    }
    return bc;
}

/* ---- Resumable Generator / Coroutine / Async-Generator Runtime ---- */

typedef enum {
    EV_BLK_LOOP = 1,
    EV_BLK_TRY,
    EV_BLK_FINALLY,
    EV_BLK_IN_FINALLY,
    EV_BLK_EXCEPT,
    EV_BLK_WITH,
    EV_BLK_COMP
} EvBCBlockKind;

typedef struct {
    EvBCBlockKind kind;
    int sp;
    int isp;
    int target_ip;
    int norm_ip;
    int has_iter;
    rt_val val;
    rt_val saved_handled;
    EvNode *del_name;
    EvFrame *saved_frame;
} EvBCBlock;

typedef enum {
    EV_PEND_NONE = 0,
    EV_PEND_EXC = 1,
    EV_PEND_RETURN = 2,
    EV_PEND_JUMP = 3
} EvBCPendKind;

typedef struct {
    EvBCPendKind kind;
    rt_val val;
    int target_ip;
    int target_depth;
    int is_break;
} EvBCPend;

typedef struct {
    rt_gen g;
    EvBC *bc;
    EvFrame frame;
    EvFrame *cur_frame;
    int ip;
    int in_subiter;
    int has_subiter_iter;
    int suspended_at_yield;
    rt_val entry_handled;
    rt_val *stack;
    int sp, stack_cap;
    EvBCBlock *blocks;
    int bsp, block_cap;
    rt_iter *iters;
    int isp, iter_cap;
    EvBCPend *pends;
    int psp, pend_cap;
} EvGenObj;

static void ev_gen_push(EvGenObj *G, rt_val v)
{
    if (G->sp == G->stack_cap) {
        int ncap = G->stack_cap ? G->stack_cap * 2 : 16;
        rt_val *ns = (rt_val *)rt_alloc((size_t)ncap * sizeof(rt_val));
        if (G->sp > 0) memcpy(ns, G->stack, (size_t)G->sp * sizeof(rt_val));
        G->stack = ns;
        G->stack_cap = ncap;
    }
    G->stack[G->sp++] = v;
}

static rt_val ev_gen_pop(EvGenObj *G)
{
    return G->stack[--G->sp];
}

static void ev_gen_push_block(EvGenObj *G, EvBCBlock b)
{
    if (G->bsp == G->block_cap) {
        int ncap = G->block_cap ? G->block_cap * 2 : 8;
        EvBCBlock *nb = (EvBCBlock *)rt_alloc((size_t)ncap * sizeof(EvBCBlock));
        if (G->bsp > 0) memcpy(nb, G->blocks, (size_t)G->bsp * sizeof(EvBCBlock));
        G->blocks = nb;
        G->block_cap = ncap;
    }
    G->blocks[G->bsp++] = b;
}

static void ev_gen_push_iter(EvGenObj *G, rt_iter it)
{
    if (G->isp == G->iter_cap) {
        int ncap = G->iter_cap ? G->iter_cap * 2 : 4;
        rt_iter *ni = (rt_iter *)rt_alloc((size_t)ncap * sizeof(rt_iter));
        if (G->isp > 0) memcpy(ni, G->iters, (size_t)G->isp * sizeof(rt_iter));
        G->iters = ni;
        G->iter_cap = ncap;
    }
    G->iters[G->isp++] = it;
}

static void ev_gen_push_pend(EvGenObj *G, EvBCPend p)
{
    if (G->psp == G->pend_cap) {
        int ncap = G->pend_cap ? G->pend_cap * 2 : 4;
        EvBCPend *np = (EvBCPend *)rt_alloc((size_t)ncap * sizeof(EvBCPend));
        if (G->psp > 0) memcpy(np, G->pends, (size_t)G->psp * sizeof(EvBCPend));
        G->pends = np;
        G->pend_cap = ncap;
    }
    G->pends[G->psp++] = p;
}

static void ev_gen_sync_handled(EvGenObj *G)
{
    for (int i = G->bsp - 1; i >= 0; i--) {
        if (G->blocks[i].kind == EV_BLK_EXCEPT) {
            rt_handled = G->blocks[i].val;
            return;
        }
    }
    rt_handled = G->entry_handled;
}

static void ev_gen_cleanup_except_block(EvGenObj *G, EvBCBlock *b)
{
    if (b->del_name) {
        rt_try dt;
        rt_try_push(&dt);
        if (RT_SETJMP(dt.jb) == 0) {
            ev_del_name(G->cur_frame, b->del_name);
            rt_try_pop(&dt);
        } else {
            (void)rt_try_caught(&dt);
        }
    }
    rt_handled = b->saved_handled;
}

static int ev_gen_count_loops(EvGenObj *G)
{
    int c = 0;
    for (int i = 0; i < G->bsp; i++) if (G->blocks[i].kind == EV_BLK_LOOP) c++;
    return c;
}

static int ev_bc_dispatch_exc(EvGenObj *G, rt_val exc)
{
    if (G->has_subiter_iter) {
        G->has_subiter_iter = 0;
        G->in_subiter = 0;
        if (G->isp > 0) G->isp--;
    }
    while (G->bsp > 0) {
        EvBCBlock b = G->blocks[--G->bsp];
        switch (b.kind) {
        case EV_BLK_TRY:
            G->sp = b.sp;
            G->isp = b.isp;
            ev_gen_push(G, exc);
            G->ip = b.target_ip;
            return 1;
        case EV_BLK_FINALLY: {
            G->sp = b.sp;
            G->isp = b.isp;
            EvBCPend p;
            memset(&p, 0, sizeof p);
            p.kind = EV_PEND_EXC;
            p.val = exc;
            ev_gen_push_pend(G, p);
            EvBCBlock inf;
            memset(&inf, 0, sizeof inf);
            inf.kind = EV_BLK_IN_FINALLY;
            inf.sp = G->sp;
            inf.isp = G->isp;
            ev_gen_push_block(G, inf);
            G->ip = b.target_ip;
            return 1;
        }
        case EV_BLK_WITH: {
            G->sp = b.sp;
            G->isp = b.isp;
            ev_gen_push(G, exc);
            ev_gen_push(G, b.val);
            ev_gen_push(G, exc);
            G->ip = b.target_ip;
            return 1;
        }
        case EV_BLK_IN_FINALLY:
            if (G->psp > 0) G->psp--;
            break;
        case EV_BLK_EXCEPT:
            ev_gen_cleanup_except_block(G, &b);
            break;
        case EV_BLK_LOOP:
            G->sp = b.sp;
            G->isp = b.isp;
            break;
        case EV_BLK_COMP:
            G->cur_frame = b.saved_frame;
            ev_cur_frame = G->cur_frame;
            break;
        }
    }
    return 0;
}

static int ev_bc_do_return(EvGenObj *G, rt_val ret, rt_val *out)
{
    while (G->bsp > 0) {
        EvBCBlock b = G->blocks[--G->bsp];
        switch (b.kind) {
        case EV_BLK_FINALLY: {
            G->sp = b.sp;
            G->isp = b.isp;
            EvBCPend p;
            memset(&p, 0, sizeof p);
            p.kind = EV_PEND_RETURN;
            p.val = ret;
            ev_gen_push_pend(G, p);
            EvBCBlock inf;
            memset(&inf, 0, sizeof inf);
            inf.kind = EV_BLK_IN_FINALLY;
            inf.sp = G->sp;
            inf.isp = G->isp;
            ev_gen_push_block(G, inf);
            G->ip = b.target_ip;
            return 1;
        }
        case EV_BLK_WITH: {
            G->sp = b.sp;
            G->isp = b.isp;
            EvBCPend p;
            memset(&p, 0, sizeof p);
            p.kind = EV_PEND_RETURN;
            p.val = ret;
            ev_gen_push_pend(G, p);
            EvBCBlock inf;
            memset(&inf, 0, sizeof inf);
            inf.kind = EV_BLK_IN_FINALLY;
            inf.sp = G->sp;
            inf.isp = G->isp;
            ev_gen_push_block(G, inf);
            ev_gen_push(G, b.val);
            G->ip = b.norm_ip;
            return 1;
        }
        case EV_BLK_IN_FINALLY:
            if (G->psp > 0) G->psp--;
            break;
        case EV_BLK_EXCEPT:
            ev_gen_cleanup_except_block(G, &b);
            break;
        case EV_BLK_LOOP:
            G->sp = b.sp;
            G->isp = b.isp;
            break;
        case EV_BLK_COMP:
            G->cur_frame = b.saved_frame;
            ev_cur_frame = G->cur_frame;
            break;
        case EV_BLK_TRY:
            break;
        }
    }
    *out = ret;
    return 0;
}

static void ev_bc_do_unwind_jump(EvGenObj *G, int target_ip, int target_depth, int is_break)
{
    while (G->bsp > 0) {
        int cur_loops = ev_gen_count_loops(G);
        EvBCBlock *top = &G->blocks[G->bsp - 1];
        if (!is_break && cur_loops == target_depth && top->kind == EV_BLK_LOOP) {
            G->ip = target_ip;
            return;
        }
        if (is_break && cur_loops == target_depth) {
            G->ip = target_ip;
            return;
        }
        EvBCBlock b = G->blocks[--G->bsp];
        switch (b.kind) {
        case EV_BLK_FINALLY: {
            G->sp = b.sp;
            G->isp = b.isp;
            EvBCPend p;
            memset(&p, 0, sizeof p);
            p.kind = EV_PEND_JUMP;
            p.target_ip = target_ip;
            p.target_depth = target_depth;
            p.is_break = is_break;
            ev_gen_push_pend(G, p);
            EvBCBlock inf;
            memset(&inf, 0, sizeof inf);
            inf.kind = EV_BLK_IN_FINALLY;
            inf.sp = G->sp;
            inf.isp = G->isp;
            ev_gen_push_block(G, inf);
            G->ip = b.target_ip;
            return;
        }
        case EV_BLK_WITH: {
            G->sp = b.sp;
            G->isp = b.isp;
            EvBCPend p;
            memset(&p, 0, sizeof p);
            p.kind = EV_PEND_JUMP;
            p.target_ip = target_ip;
            p.target_depth = target_depth;
            p.is_break = is_break;
            ev_gen_push_pend(G, p);
            EvBCBlock inf;
            memset(&inf, 0, sizeof inf);
            inf.kind = EV_BLK_IN_FINALLY;
            inf.sp = G->sp;
            inf.isp = G->isp;
            ev_gen_push_block(G, inf);
            ev_gen_push(G, b.val);
            G->ip = b.norm_ip;
            return;
        }
        case EV_BLK_IN_FINALLY:
            if (G->psp > 0) G->psp--;
            break;
        case EV_BLK_EXCEPT:
            ev_gen_cleanup_except_block(G, &b);
            break;
        case EV_BLK_LOOP:
            G->sp = b.sp;
            G->isp = b.isp;
            break;
        case EV_BLK_COMP:
            G->cur_frame = b.saved_frame;
            ev_cur_frame = G->cur_frame;
            break;
        case EV_BLK_TRY:
            break;
        }
    }
    G->ip = target_ip;
}

static int ev_bc_run(EvGenObj *G, int *mode_io, rt_val *sent_io, rt_val *out)
{
    EvBC *bc = G->bc;
    if (G->suspended_at_yield) {
        G->suspended_at_yield = 0;
        int m = *mode_io;
        rt_val s = *sent_io;
        *mode_io = RT_GEN_SEND;
        *sent_io = rt_val_none();
        if (m == RT_GEN_THROW) {
            if (!ev_bc_dispatch_exc(G, s)) rt_raise_again(s);
        } else if (m == RT_GEN_CLOSE) {
            rt_val ge = rt_exc_make(&rt_exc_GeneratorExit, 0, NULL);
            if (!ev_bc_dispatch_exc(G, ge)) rt_raise_again(ge);
        } else {
            ev_gen_push(G, s);
        }
    }

    while (G->ip < bc->len) {
        EvInsn ins = bc->code[G->ip++];
        EvFrame *F = G->cur_frame;
        switch (ins.op) {
        case EV_OP_NOP:
            break;
        case EV_OP_EVAL_EXPR:
            ev_gen_push(G, ev_eval_expr(F, bc->nodes[ins.arg]));
            break;
        case EV_OP_EXEC_STMT:
            (void)ev_exec_stmt(F, bc->nodes[ins.arg]);
            break;
        case EV_OP_PUSH_NONE:
            ev_gen_push(G, rt_val_none());
            break;
        case EV_OP_PUSH_BOOL:
            ev_gen_push(G, rt_val_bool(ins.arg != 0));
            break;
        case EV_OP_PUSH_EXC_CLS:
            ev_gen_push(G, rt_val_class(&rt_exc_StopAsyncIteration));
            break;
        case EV_OP_POP:
            (void)ev_gen_pop(G);
            break;
        case EV_OP_DUP:
            ev_gen_push(G, G->stack[G->sp - 1]);
            break;
        case EV_OP_DUP2: {
            rt_val a = G->stack[G->sp - 2];
            rt_val b = G->stack[G->sp - 1];
            ev_gen_push(G, a);
            ev_gen_push(G, b);
            break;
        }
        case EV_OP_ROT2: {
            rt_val t = G->stack[G->sp - 1];
            G->stack[G->sp - 1] = G->stack[G->sp - 2];
            G->stack[G->sp - 2] = t;
            break;
        }
        case EV_OP_ROT3: {
            rt_val c = G->stack[G->sp - 1];
            G->stack[G->sp - 1] = G->stack[G->sp - 2];
            G->stack[G->sp - 2] = G->stack[G->sp - 3];
            G->stack[G->sp - 3] = c;
            break;
        }
        case EV_OP_ASSIGN_TARGET:
            ev_assign_target(F, bc->nodes[ins.arg], ev_gen_pop(G));
            break;
        case EV_OP_STORE_NAME:
            ev_store_name(F, bc->nodes[ins.arg], G->stack[G->sp - 1]);
            break;
        case EV_OP_LOAD_NAME:
            ev_gen_push(G, ev_load_name(F, bc->nodes[ins.arg]));
            break;
        case EV_OP_UNARY: {
            rt_val v = ev_gen_pop(G);
            switch ((EvOp)ins.arg) {
            case EV_OP_UPLUS:  ev_gen_push(G, rt_val_pos(v)); break;
            case EV_OP_UMINUS: ev_gen_push(G, rt_val_neg(v)); break;
            case EV_OP_INVERT: ev_gen_push(G, rt_val_invert(v)); break;
            case EV_OP_NOT:    ev_gen_push(G, rt_val_bool(!rt_vtruthy(v))); break;
            default: rt_fail("RuntimeError", "unknown unary op");
            }
            break;
        }
        case EV_OP_BINOP: {
            rt_val b = ev_gen_pop(G);
            rt_val a = ev_gen_pop(G);
            ev_gen_push(G, ev_apply_binop((EvOp)ins.arg, a, b));
            break;
        }
        case EV_OP_AUGOP: {
            rt_val b = ev_gen_pop(G);
            rt_val a = ev_gen_pop(G);
            ev_gen_push(G, ev_apply_augop((EvOp)ins.arg, a, b));
            break;
        }
        case EV_OP_CMP: {
            rt_val b = ev_gen_pop(G);
            rt_val a = ev_gen_pop(G);
            ev_gen_push(G, ev_apply_cmp((EvOp)ins.arg, a, b));
            break;
        }
        case EV_OP_GETATTR: {
            rt_val obj = ev_gen_pop(G);
            ev_gen_push(G, rt_val_getattr(obj, bc->names[ins.arg]));
            break;
        }
        case EV_OP_SETATTR: {
            rt_val v = ev_gen_pop(G);
            rt_val obj = ev_gen_pop(G);
            rt_val_setattr(obj, bc->names[ins.arg], v);
            break;
        }
        case EV_OP_GETITEM: {
            rt_val idx = ev_gen_pop(G);
            rt_val obj = ev_gen_pop(G);
            ev_gen_push(G, rt_val_getitem(obj, idx));
            break;
        }
        case EV_OP_SETITEM: {
            rt_val v = ev_gen_pop(G);
            rt_val idx = ev_gen_pop(G);
            rt_val obj = ev_gen_pop(G);
            rt_val_setitem(obj, idx, v);
            break;
        }
        case EV_OP_SLICE_GET: {
            rt_val st = ev_gen_pop(G);
            rt_val up = ev_gen_pop(G);
            rt_val lo = ev_gen_pop(G);
            rt_val obj = ev_gen_pop(G);
            ev_gen_push(G, rt_val_slice(obj, lo, up, st));
            break;
        }
        case EV_OP_SLICE_SET: {
            rt_val v = ev_gen_pop(G);
            rt_val st = ev_gen_pop(G);
            rt_val up = ev_gen_pop(G);
            rt_val lo = ev_gen_pop(G);
            rt_val obj = ev_gen_pop(G);
            rt_val_setslice(obj, lo, up, st, v);
            break;
        }
        case EV_OP_BUILD_SLICE: {
            rt_val st = ev_gen_pop(G);
            rt_val up = ev_gen_pop(G);
            rt_val lo = ev_gen_pop(G);
            rt_val a3[3] = { lo, up, st };
            ev_gen_push(G, rt_val_call(rt_val_class(&rt_type_slice), a3, 3));
            break;
        }
        case EV_OP_BUILD_LIST: {
            int n = ins.arg;
            rt_list *l = rt_list_new();
            int base = G->sp - n;
            for (int i = 0; i < n; i++) rt_list_append(l, G->stack[base + i]);
            G->sp = base;
            ev_gen_push(G, rt_val_list(l));
            break;
        }
        case EV_OP_BUILD_TUPLE: {
            if (ins.arg < 0) {
                rt_val lv = ev_gen_pop(G);
                ev_gen_push(G, rt_val_tuple(rt_tuple_from_list(rt_val_list_ptr(lv))));
            } else {
                int n = ins.arg;
                int base = G->sp - n;
                rt_tuple *t = n == 0 ? rt_tuple_empty() : rt_tuple_from(n, &G->stack[base]);
                G->sp = base;
                ev_gen_push(G, rt_val_tuple(t));
            }
            break;
        }
        case EV_OP_BUILD_SET: {
            int n = ins.arg;
            rt_val s = rt_set_empty(0);
            int base = G->sp - n;
            for (int i = 0; i < n; i++) rt_set_add(rt_val_set_ptr(s), G->stack[base + i]);
            G->sp = base;
            ev_gen_push(G, s);
            break;
        }
        case EV_OP_BUILD_DICT: {
            int n = ins.arg;
            rt_dict *d = rt_dict_new();
            int base = G->sp - 2 * n;
            for (int i = 0; i < n; i++) rt_dict_set(d, G->stack[base + 2 * i], G->stack[base + 2 * i + 1]);
            G->sp = base;
            ev_gen_push(G, rt_val_dict(d));
            break;
        }
        case EV_OP_LIST_APPEND: {
            rt_val v = ev_gen_pop(G);
            rt_list_append(rt_val_list_ptr(G->stack[G->sp - ins.arg]), v);
            break;
        }
        case EV_OP_LIST_EXTEND: {
            rt_val it = ev_gen_pop(G);
            rt_list_extend(rt_val_list_ptr(G->stack[G->sp - ins.arg]), it);
            break;
        }
        case EV_OP_SET_ADD: {
            rt_val v = ev_gen_pop(G);
            if (ins.arg < 0) {
                rt_iter it = rt_val_iter(v);
                rt_val item;
                while (rt_iter_next(&it, &item)) rt_set_add(rt_val_set_ptr(G->stack[G->sp - 1]), item);
            } else {
                rt_set_add(rt_val_set_ptr(G->stack[G->sp - ins.arg]), v);
            }
            break;
        }
        case EV_OP_DICT_SET: {
            rt_val v = ev_gen_pop(G);
            rt_val k = ev_gen_pop(G);
            rt_dict_set(rt_val_dict_ptr(G->stack[G->sp - ins.arg + 1]), k, v);
            break;
        }
        case EV_OP_DICT_UPDATE: {
            rt_val m = ev_gen_pop(G);
            rt_dict_update_map(rt_val_dict_ptr(G->stack[G->sp - ins.arg]), m);
            break;
        }
        case EV_OP_CALL_STAR_EXTEND: {
            rt_val v = ev_gen_pop(G);
            rt_star_extend(rt_val_list_ptr(G->stack[G->sp - ins.arg]), v);
            break;
        }
        case EV_OP_CALL_KW_SET: {
            rt_val v = ev_gen_pop(G);
            rt_val kw = G->stack[G->sp - 1];
            rt_val callee = G->stack[G->sp - 3];
            rt_kwargs_set_c(rt_val_dict_ptr(kw), bc->strs[ins.arg], v, callee);
            break;
        }
        case EV_OP_CALL_KW_MERGE: {
            rt_val v = ev_gen_pop(G);
            rt_val kw = G->stack[G->sp - 1];
            rt_val callee = G->stack[G->sp - 3];
            rt_kwargs_merge(rt_val_dict_ptr(kw), v, callee);
            break;
        }
        case EV_OP_CALL_EX: {
            rt_val kw = ev_gen_pop(G);
            rt_val pos = ev_gen_pop(G);
            rt_val callee = ev_gen_pop(G);
            ev_gen_push(G, rt_call_ex(callee, rt_val_list_ptr(pos), rt_val_is_dict(kw) ? rt_val_dict_ptr(kw) : NULL));
            break;
        }
        case EV_OP_PUSH_STR_LIT:
            ev_gen_push(G, rt_val_str((rt_str){ bc->strs[ins.arg], (int64_t)bc->str_lens[ins.arg] }));
            break;
        case EV_OP_FORMAT_VAL: {
            rt_str spec = { "", 0 };
            if (ins.arg2) {
                rt_val sv = ev_gen_pop(G);
                if (!rt_val_is_str(sv)) rt_fail("TypeError", "format spec must be a str");
                spec = *rt_val_str_ptr(sv);
            }
            rt_val v = ev_gen_pop(G);
            if (ins.arg == 's') v = rt_val_str(rt_val_to_str(v));
            else if (ins.arg == 'r') v = rt_val_str(rt_val_repr(v));
            else if (ins.arg == 'a') v = rt_val_str(rt_val_ascii(v));
            rt_str fs = (ins.arg != 0 && !ins.arg2) ? *rt_val_str_ptr(v) : rt_val_format(v, spec);
            ev_gen_push(G, rt_val_str(fs));
            break;
        }
        case EV_OP_STR_JOIN: {
            int n = ins.arg;
            EvBuf ob;
            ev_buf_init(&ob);
            int base = G->sp - n;
            for (int i = 0; i < n; i++) {
                rt_str s = *rt_val_str_ptr(G->stack[base + i]);
                ev_buf_puts(&ob, s.p, (size_t)s.len);
            }
            G->sp = base;
            const char *cp = ob.len > 0 ? ev_strndup(ob.data, ob.len) : "";
            ev_gen_push(G, rt_val_str((rt_str){ cp, (int64_t)ob.len }));
            break;
        }
        case EV_OP_JUMP:
            G->ip = ins.arg;
            break;
        case EV_OP_JUMP_IF_FALSE:
            if (!rt_vtruthy(ev_gen_pop(G))) G->ip = ins.arg;
            break;
        case EV_OP_JUMP_IF_TRUE:
            if (rt_vtruthy(ev_gen_pop(G))) G->ip = ins.arg;
            break;
        case EV_OP_JUMP_IF_FALSE_OR_POP:
            if (!rt_vtruthy(G->stack[G->sp - 1])) G->ip = ins.arg;
            else (void)ev_gen_pop(G);
            break;
        case EV_OP_JUMP_IF_TRUE_OR_POP:
            if (rt_vtruthy(G->stack[G->sp - 1])) G->ip = ins.arg;
            else (void)ev_gen_pop(G);
            break;
        case EV_OP_GET_ITER:
            ev_gen_push_iter(G, rt_val_iter(ev_gen_pop(G)));
            break;
        case EV_OP_FOR_ITER: {
            rt_val item;
            if (rt_iter_next(&G->iters[G->isp - 1], &item)) {
                ev_gen_push(G, item);
            } else {
                G->isp--;
                G->ip = ins.arg;
            }
            break;
        }
        case EV_OP_PUSH_LOOP: {
            EvBCBlock b;
            memset(&b, 0, sizeof b);
            b.kind = EV_BLK_LOOP;
            b.sp = G->sp - ins.arg2;
            b.isp = G->isp - (ins.arg ? 1 : 0);
            b.has_iter = ins.arg;
            ev_gen_push_block(G, b);
            break;
        }
        case EV_OP_POP_BLOCK: {
            EvBCBlock b = G->blocks[--G->bsp];
            if (b.kind == EV_BLK_LOOP) {
                G->sp = b.sp;
                G->isp = b.isp;
            }
            break;
        }
        case EV_OP_UNWIND_JUMP: {
            int is_br = (ins.arg2 >> 30) & 1;
            int td = ins.arg2 & 0x3FFFFFFF;
            ev_bc_do_unwind_jump(G, ins.arg, td, is_br);
            break;
        }
        case EV_OP_PUSH_TRY: {
            EvBCBlock b;
            memset(&b, 0, sizeof b);
            b.kind = EV_BLK_TRY;
            b.sp = G->sp;
            b.isp = G->isp;
            b.target_ip = ins.arg;
            ev_gen_push_block(G, b);
            break;
        }
        case EV_OP_PUSH_FINALLY: {
            EvBCBlock b;
            memset(&b, 0, sizeof b);
            b.kind = EV_BLK_FINALLY;
            b.sp = G->sp;
            b.isp = G->isp;
            b.target_ip = ins.arg;
            ev_gen_push_block(G, b);
            break;
        }
        case EV_OP_FINALLY_ENTER_NORMAL: {
            G->bsp--;
            EvBCPend p;
            memset(&p, 0, sizeof p);
            p.kind = EV_PEND_NONE;
            ev_gen_push_pend(G, p);
            EvBCBlock inf;
            memset(&inf, 0, sizeof inf);
            inf.kind = EV_BLK_IN_FINALLY;
            inf.sp = G->sp;
            inf.isp = G->isp;
            ev_gen_push_block(G, inf);
            break;
        }
        case EV_OP_END_FINALLY: {
            if (G->bsp > 0 && G->blocks[G->bsp - 1].kind == EV_BLK_IN_FINALLY) G->bsp--;
            EvBCPend p = G->pends[--G->psp];
            if (p.kind == EV_PEND_EXC) {
                if (!ev_bc_dispatch_exc(G, p.val)) rt_raise_again(p.val);
            } else if (p.kind == EV_PEND_RETURN) {
                if (!ev_bc_do_return(G, p.val, out)) return 0;
            } else if (p.kind == EV_PEND_JUMP) {
                ev_bc_do_unwind_jump(G, p.target_ip, p.target_depth, p.is_break);
            }
            break;
        }
        case EV_OP_EXC_MATCH: {
            rt_val spec = ev_gen_pop(G);
            rt_val exc = ev_gen_pop(G);
            ev_gen_push(G, rt_val_bool(rt_exc_match_val(exc, spec) != 0));
            break;
        }
        case EV_OP_ENTER_HANDLER: {
            EvBCBlock b;
            memset(&b, 0, sizeof b);
            b.kind = EV_BLK_EXCEPT;
            b.sp = G->sp;
            b.isp = G->isp;
            b.val = G->stack[G->sp - 1];
            b.saved_handled = rt_handled;
            b.del_name = (ins.arg >= 0) ? bc->nodes[ins.arg] : NULL;
            rt_handled = b.val;
            ev_gen_push_block(G, b);
            break;
        }
        case EV_OP_EXIT_HANDLER: {
            EvBCBlock b = G->blocks[--G->bsp];
            ev_gen_cleanup_except_block(G, &b);
            break;
        }
        case EV_OP_RAISE:
            if (ins.arg == 0) rt_reraise();
            else if (ins.arg == 1) rt_raise_val(ev_gen_pop(G));
            else {
                rt_val c = ev_gen_pop(G);
                rt_val e = ev_gen_pop(G);
                rt_raise_from(e, c);
            }
            break;
        case EV_OP_RAISE_TOP_AGAIN: {
            rt_val exc = ev_gen_pop(G);
            if (!ev_bc_dispatch_exc(G, exc)) rt_raise_again(exc);
            break;
        }
        case EV_OP_WITH_ENTER:
            ev_gen_push(G, rt_with_enter(ev_gen_pop(G)));
            break;
        case EV_OP_WITH_AENTER:
            ev_gen_push(G, rt_with_aenter(ev_gen_pop(G)));
            break;
        case EV_OP_PUSH_WITH: {
            rt_val mgr = ev_gen_pop(G);
            EvBCBlock b;
            memset(&b, 0, sizeof b);
            b.kind = EV_BLK_WITH;
            b.sp = G->sp - 1;
            b.isp = G->isp;
            b.target_ip = ins.arg;
            b.norm_ip = ins.arg2;
            b.val = mgr;
            ev_gen_push_block(G, b);
            break;
        }
        case EV_OP_WITH_LEAVE_NORMAL: {
            EvBCBlock b = G->blocks[--G->bsp];
            EvBCPend p;
            memset(&p, 0, sizeof p);
            p.kind = EV_PEND_NONE;
            ev_gen_push_pend(G, p);
            EvBCBlock inf;
            memset(&inf, 0, sizeof inf);
            inf.kind = EV_BLK_IN_FINALLY;
            inf.sp = G->sp;
            inf.isp = G->isp;
            ev_gen_push_block(G, inf);
            ev_gen_push(G, b.val);
            break;
        }
        case EV_OP_WITH_EXIT_NONE:
            (void)rt_with_exit_none(ev_gen_pop(G));
            break;
        case EV_OP_WITH_AEXIT_NONE:
            ev_gen_push(G, rt_with_aexit_none(ev_gen_pop(G)));
            break;
        case EV_OP_WITH_EXIT_EXC: {
            rt_val exc = ev_gen_pop(G);
            rt_val mgr = ev_gen_pop(G);
            ev_gen_push(G, rt_val_bool(rt_with_exit(mgr, exc) != 0));
            break;
        }
        case EV_OP_WITH_AEXIT_EXC: {
            rt_val exc = ev_gen_pop(G);
            rt_val mgr = ev_gen_pop(G);
            ev_gen_push(G, rt_with_aexit(mgr, exc));
            break;
        }
        case EV_OP_AITER:
            ev_gen_push(G, rt_aiter(ev_gen_pop(G)));
            break;
        case EV_OP_ANEXT:
            ev_gen_push(G, rt_anext(G->stack[G->sp - 1]));
            break;
        case EV_OP_MATCH_PAT: {
            rt_val subj = G->stack[G->sp - 1];
            ev_gen_push(G, rt_val_bool(ev_match_pattern(F, bc->pats[ins.arg], subj) != 0));
            break;
        }
        case EV_OP_ASSERT_FAIL:
            if (ins.arg) {
                rt_val msg = ev_gen_pop(G);
                rt_raise_val(rt_exc_make(&rt_exc_AssertionError, 1, &msg));
            }
            rt_assert_fail();
        case EV_OP_YIELD:
            *out = ev_gen_pop(G);
            G->suspended_at_yield = 1;
            return 1;
        case EV_OP_YIELD_AGEN:
            *out = rt_agen_wrap(ev_gen_pop(G));
            G->suspended_at_yield = 1;
            return 1;
        case EV_OP_START_YIELD_FROM:
            ev_gen_push_iter(G, rt_val_iter(ev_gen_pop(G)));
            G->has_subiter_iter = 1;
            G->in_subiter = 0;
            break;
        case EV_OP_START_AWAIT:
            ev_gen_push_iter(G, rt_await_iter(ev_gen_pop(G)));
            G->has_subiter_iter = 1;
            G->in_subiter = 0;
            break;
        case EV_OP_STEP_SUBITER: {
            int m = G->in_subiter ? *mode_io : RT_GEN_SEND;
            rt_val s = G->in_subiter ? *sent_io : rt_val_none();
            *mode_io = RT_GEN_SEND;
            *sent_io = rt_val_none();
            rt_val sub_out = rt_val_none();
            if (rt_gen_yield_from(&G->iters[G->isp - 1], m, s, &sub_out)) {
                G->in_subiter = 1;
                G->ip--;
                *out = sub_out;
                return 1;
            }
            G->in_subiter = 0;
            G->has_subiter_iter = 0;
            G->isp--;
            ev_gen_push(G, sub_out);
            break;
        }
        case EV_OP_RETURN: {
            rt_val ret = ev_gen_pop(G);
            if (!ev_bc_do_return(G, ret, out)) return 0;
            break;
        }
        case EV_OP_COMP_PUSH_FRAME: {
            EvNode *cn = bc->nodes[ins.arg];
            EvScope *csc = cn->u.comp.scope;
            EvFrame *cf = (EvFrame *)rt_alloc(sizeof *cf);
            memset(cf, 0, sizeof *cf);
            cf->scope = csc;
            cf->globals = F->globals;
            cf->locals = (F->scope->kind == EV_SCOPE_MODULE || F->scope->kind == EV_SCOPE_COMP) ? F->locals : rt_val_none();
            cf->builtins = F->builtins;
            cf->mode = EV_MODE_EXEC;
            cf->prev = F;
            if (csc->nlocals > 0) {
                cf->slots = (rt_val *)rt_alloc((size_t)csc->nlocals * sizeof(rt_val));
                for (int i = 0; i < csc->nlocals; i++) {
                    cf->slots[i] = csc->is_cell[i] ? rt_cell_new() : ev_val_dummy();
                }
            }
            if (csc->nfrees > 0) {
                cf->frees = (rt_val *)rt_alloc((size_t)csc->nfrees * sizeof(rt_val));
                for (int i = 0; i < csc->nfrees; i++) {
                    EvFreeSpec fs = csc->frees[i];
                    cf->frees[i] = fs.from_free ? F->frees[fs.parent_idx] : F->slots[fs.parent_idx];
                }
            }
            EvBCBlock b;
            memset(&b, 0, sizeof b);
            b.kind = EV_BLK_COMP;
            b.sp = G->sp;
            b.isp = G->isp;
            b.saved_frame = F;
            ev_gen_push_block(G, b);
            G->cur_frame = cf;
            ev_cur_frame = cf;
            break;
        }
        case EV_OP_COMP_POP_FRAME: {
            EvBCBlock b = G->blocks[--G->bsp];
            G->cur_frame = b.saved_frame;
            ev_cur_frame = G->cur_frame;
            break;
        }
        }
    }
    *out = rt_val_none();
    return 0;
}

static int ev_gen_resume(rt_gen *g, int mode, rt_val sent, rt_val *out)
{
    EvGenObj *G = (EvGenObj *)g;
    rt_enter();
    EvFrame *volatile saved_cur = ev_cur_frame;
    G->entry_handled = rt_handled;
    G->frame.prev = saved_cur;
    ev_cur_frame = G->cur_frame;

    volatile int cur_mode_v = mode;
    volatile rt_val cur_sent_v = sent;
    for (;;) {
        rt_try t;
        rt_try_push(&t);
        if (RT_SETJMP(t.jb) == 0) {
            int cur_mode = cur_mode_v;
            rt_val cur_sent = cur_sent_v;
            int r = ev_bc_run(G, &cur_mode, &cur_sent, out);
            rt_try_pop(&t);
            ev_cur_frame = saved_cur;
            rt_leave();
            return r;
        } else {
            rt_val exc = rt_try_caught(&t);
            ev_gen_sync_handled(G);
            if (!ev_bc_dispatch_exc(G, exc)) {
                ev_cur_frame = saved_cur;
                rt_leave();
                rt_raise_again(exc);
            }
            cur_mode_v = RT_GEN_SEND;
            cur_sent_v = rt_val_none();
        }
    }
}

static rt_val ev_spawn_gen(EvNode *fn, EvScope *sc, rt_val globals, rt_val builtins,
                           rt_val *free_cells, rt_val *init_args, int64_t ninit_args)
{
    rt_class *cls = &rt_gen_class;
    if (sc->is_async && sc->is_gen) cls = &rt_agen_class;
    else if (sc->is_async) cls = &rt_coro_class;

    EvGenObj *G = (EvGenObj *)rt_obj_new(cls, sizeof *G);
    rt_gen_init(&G->g, ev_gen_resume, sc->qualname);
    G->bc = fn->u.func.bc;
    G->frame.scope = sc;
    G->frame.globals = globals;
    G->frame.locals = rt_val_none();
    G->frame.builtins = builtins;
    G->frame.frees = free_cells;
    G->frame.mode = EV_MODE_EXEC;
    if (sc->nlocals > 0) {
        G->frame.slots = (rt_val *)rt_alloc((size_t)sc->nlocals * sizeof(rt_val));
        for (int i = 0; i < sc->nlocals; i++) {
            G->frame.slots[i] = sc->is_cell[i] ? rt_cell_new() : ev_val_dummy();
        }
    }
    for (int64_t i = 0; i < ninit_args && i < sc->nlocals; i++) {
        if (sc->is_cell[i]) (void)rt_cell_set(G->frame.slots[i], init_args[i]);
        else G->frame.slots[i] = init_args[i];
    }
    G->cur_frame = &G->frame;
    return rt_val_obj(&G->g.base);
}

/* =========================================================================
 * Stage 5: compile() / eval() / exec() Public Entry Points & Hooks
 * ========================================================================= */

static void ev_extract_source(rt_val src, const char *fn_name, const char **out_p, size_t *out_len)
{
    const char *p = NULL;
    size_t len = 0;
    if (rt_val_is_str(src)) {
        p = rt_val_str_ptr(src)->p;
        len = (size_t)rt_val_str_ptr(src)->len;
    } else if (rt_val_is_bytes(src) || rt_val_is_bytearray(src)) {
        p = (const char *)rt_val_bytes_ptr(src)->p;
        len = (size_t)rt_val_bytes_ptr(src)->len;
        /* Strip UTF-8 BOM if present */
        if (len >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
            p += 3;
            len -= 3;
        }
    } else {
        rt_fail_fmt("TypeError", "%s() arg 1 must be a string, bytes or code object", fn_name);
    }
    if (len > 0 && memchr(p, '\0', len) != NULL) {
        rt_fail("SyntaxError", "source code string cannot contain null bytes");
    }
    *out_p = p;
    *out_len = len;
}

static EvCode *ev_compile_internal(const char *src, size_t len, const char *filename, int mode)
{
    ev_init_types();
    rt_gc_imm_begin();
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        EvNode *root = ev_parse_source(src, len, filename, mode);
        EvScope *mod_scope = ev_scope_new(EV_SCOPE_MODULE, NULL, filename, "<module>", "<module>");
        ev_scope_collect(mod_scope, root);
        ev_scope_finalize_locals(mod_scope, 0, 1);
        ev_scope_resolve(mod_scope, root, 0);

        rt_class_ready_inline(&rt_type_code);
        EvCode *code = (EvCode *)rt_alloc_kind(sizeof *code, RT_GCK_IMMUTABLE);
        code->hdr.cls = &rt_type_code;
        code->filename = ev_strdup(filename);
        code->name = "<module>";
        code->qualname = "<module>";
        code->mode = mode;
        code->firstlineno = 1;
        code->root = root;
        code->scope = mod_scope;
        rt_try_pop(&t);
        rt_gc_imm_end();
        return code;
    } else {
        rt_val exc = rt_try_caught(&t);
        rt_gc_imm_end();
        rt_raise_again(exc);
    }
}

static rt_val ev_run_code(EvCode *code, rt_val globals, rt_val locals, int want_value)
{
    ev_init_types();
    rt_val bi = ev_builtins_dict_val();
    if (rt_val_is_dict(globals)) {
        rt_val existing_bi;
        if (!dict_lookup_name(rt_val_dict_ptr(globals), ev_nm_builtins, &existing_bi)) {
            dict_set_name(rt_val_dict_ptr(globals), ev_nm_builtins, bi);
        }
    }

    EvFrame frame;
    memset(&frame, 0, sizeof frame);
    frame.scope = code->scope;
    frame.globals = globals;
    frame.locals = locals;
    frame.builtins = bi;
    frame.mode = code->mode;
    frame.prev = ev_cur_frame;

    EvFrame *saved = ev_cur_frame;
    ev_cur_frame = &frame;

    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        rt_val res = rt_val_none();
        if (code->mode == EV_MODE_EVAL) {
            rt_val v = ev_eval_expr(&frame, code->root);
            if (want_value) res = v;
        } else {
            (void)ev_exec_suite(&frame, code->root);
        }
        rt_try_pop(&t);
        ev_cur_frame = saved;
        return res;
    } else {
        rt_val exc = rt_try_caught(&t);
        ev_cur_frame = saved;
        rt_raise_again(exc);
    }
}

static void ev_check_globals_locals(const char *fn_name, rt_val *globals, rt_val *locals)
{
    if (rt_val_is_dummy(*globals)) *globals = rt_val_none();
    if (rt_val_is_dummy(*locals)) *locals = rt_val_none();
    if (!rt_val_is_none(*globals) && !rt_val_is_dict(*globals)) {
        if (strcmp(fn_name, "eval") == 0) {
            rt_fail("TypeError", "globals must be a real dict; try eval(expr, {}, mapping)");
        }
        rt_fail_fmt("TypeError", "exec() globals must be a dict or a frozendict, not %s", tag_name(*globals));
    }
    if (!rt_val_is_none(*locals) && !rt_val_is_dict(*locals) && !rt_val_is_obj(*locals)) {
        rt_fail_fmt("TypeError", "locals must be a mapping or None, not %s", tag_name(*locals));
    }
}

static rt_val ev_eval_impl(rt_val *a, int64_t n)
{
    (void)n;
    ev_init_types();
    rt_val src = a[0];
    rt_val globals = a[1];
    rt_val locals = a[2];
    ev_check_globals_locals("eval", &globals, &locals);

    EvCode *code = NULL;
    if (rt_val_is_obj(src) && rt_val_obj_ptr(src)->cls == &rt_type_code) {
        code = (EvCode *)rt_val_obj_ptr(src);
    } else {
        const char *p = NULL;
        size_t len = 0;
        ev_extract_source(src, "eval", &p, &len);
        /* CPython strips leading spaces/tabs before parsing in eval() */
        while (len > 0 && (*p == ' ' || *p == '\t')) { p++; len--; }
        code = ev_compile_internal(p, len, "<string>", EV_MODE_EVAL);
    }
    return ev_run_code(code, globals, locals, 1);
}

static rt_val ev_exec_impl(rt_val *a, int64_t n)
{
    (void)n;
    ev_init_types();
    /* sig: (source, globals=None, locals=None, *, closure=None) */
    rt_val src = a[0];
    rt_val globals = a[1];
    rt_val locals = a[2];
    rt_val closure = a[3];
    ev_check_globals_locals("exec", &globals, &locals);
    if (!rt_val_is_none(closure) && !rt_val_is_dummy(closure)) {
        if (!rt_val_is_obj(src) || rt_val_obj_ptr(src)->cls != &rt_type_code) {
            rt_fail("TypeError", "cannot use a closure with this code object");
        }
        rt_fail("TypeError", "cannot use a closure with this code object");
    }

    EvCode *code = NULL;
    if (rt_val_is_obj(src) && rt_val_obj_ptr(src)->cls == &rt_type_code) {
        code = (EvCode *)rt_val_obj_ptr(src);
    } else {
        const char *p = NULL;
        size_t len = 0;
        ev_extract_source(src, "exec", &p, &len);
        code = ev_compile_internal(p, len, "<string>", EV_MODE_EXEC);
    }
    (void)ev_run_code(code, globals, locals, 0);
    return rt_val_none();
}

#include "rt_core_eval_ast.inc"

static rt_val ev_compile_impl(rt_val *a, int64_t n)
{
    (void)n;
    ev_init_types();
    /* sig: (source, filename, mode, flags=0, dont_inherit=False, optimize=-1, *, module=None, _feature_version=-1) */
    rt_val src = a[0];
    rt_val fn_v = a[1];
    rt_val mode_v = a[2];
    rt_val flags_v = a[3];
    rt_val dont_v = a[4];
    rt_val opt_v = a[5];
    (void)a[6]; /* module */
    (void)a[7]; /* _feature_version */

    const char *filename = "<string>";
    if (rt_val_is_str(fn_v)) {
        filename = ev_strndup(rt_val_str_ptr(fn_v)->p, (size_t)rt_val_str_ptr(fn_v)->len);
    } else if (rt_val_is_bytes(fn_v)) {
        filename = ev_strndup((const char *)rt_val_bytes_ptr(fn_v)->p, (size_t)rt_val_bytes_ptr(fn_v)->len);
    } else {
        rt_fail_fmt("TypeError", "compile() argument 'filename' must be str or bytes, not %s", tag_name(fn_v));
    }

    if (!rt_val_is_str(mode_v)) {
        rt_fail_fmt("TypeError", "compile() argument 'mode' must be str, not %s", tag_name(mode_v));
    }
    if (!rt_val_is_int(flags_v) && !rt_val_is_bool(flags_v)) {
        rt_fail("TypeError", "compile() argument 'flags' must be int");
    }
    int64_t flags = rt_val_i48(flags_v);
    int only_ast = (flags & 0x0400) != 0;

    int mode = EV_MODE_EXEC;
    int is_func_type = 0;
    if (rt_val_str_ptr(mode_v)->len == 4 && memcmp(rt_val_str_ptr(mode_v)->p, "eval", 4) == 0) mode = EV_MODE_EVAL;
    else if (rt_val_str_ptr(mode_v)->len == 4 && memcmp(rt_val_str_ptr(mode_v)->p, "exec", 4) == 0) mode = EV_MODE_EXEC;
    else if (rt_val_str_ptr(mode_v)->len == 6 && memcmp(rt_val_str_ptr(mode_v)->p, "single", 6) == 0) mode = EV_MODE_SINGLE;
    else if (only_ast && rt_val_str_ptr(mode_v)->len == 9 && memcmp(rt_val_str_ptr(mode_v)->p, "func_type", 9) == 0) is_func_type = 1;
    else rt_fail("ValueError", "compile() mode must be 'exec', 'eval' or 'single'");

    (void)dont_v;
    if (!rt_val_is_int(opt_v) && !rt_val_is_bool(opt_v)) {
        rt_fail("TypeError", "compile() argument 'optimize' must be int");
    }
    if (rt_val_i48(opt_v) < -1 || rt_val_i48(opt_v) > 2) {
        rt_fail("ValueError", "compile(): invalid optimize value");
    }

    if (rt_ast_is_node(src)) {
        if (only_ast) return src;
        EvCode *code = ev_compile_from_ast(src, filename, mode);
        return rt_val_obj(&code->hdr);
    }

    const char *p = NULL;
    size_t len = 0;
    ev_extract_source(src, "compile", &p, &len);

    if (only_ast) {
        if (is_func_type) {
            EvParser P;
            P.filename = filename;
            ev_lex_init(&P.lex, p, len, filename, EV_MODE_EVAL);
            ev_expect(&P, EV_TOK_LPAREN, "expected '('");
            rt_list *argtypes = rt_list_new();
            if (P.lex.cur.kind != EV_TOK_RPAREN) {
                for (;;) {
                    if (ev_match(&P, EV_TOK_DSTAR) || ev_match(&P, EV_TOK_STAR)) {
                        rt_list_append(argtypes, ev_expr_to_ast(ev_parse_expr(&P), RT_AST_LOAD));
                    } else {
                        rt_list_append(argtypes, ev_expr_to_ast(ev_parse_expr(&P), RT_AST_LOAD));
                    }
                    if (!ev_match(&P, EV_TOK_COMMA)) break;
                    if (P.lex.cur.kind == EV_TOK_RPAREN) break;
                }
            }
            ev_expect(&P, EV_TOK_RPAREN, "expected ')'");
            ev_expect(&P, EV_TOK_ARROW, "expected '->'");
            EvNode *ret = ev_parse_expr(&P);
            if (P.lex.cur.kind != EV_TOK_EOF) ev_syntax_err(filename, P.lex.cur.line, "invalid syntax");
            rt_ast_init_types();
            rt_val ft = rt_ast_node_new(RT_AST_FUNCTION_TYPE);
            rt_ast_set_field(ft, "argtypes", rt_val_list(argtypes));
            rt_ast_set_field(ft, "returns", ev_expr_to_ast(ret, RT_AST_LOAD));
            return ft;
        }
        if (mode == EV_MODE_EVAL) {
            while (len > 0 && (*p == ' ' || *p == '\t')) { p++; len--; }
        }
        rt_gc_imm_begin();
        rt_try t;
        rt_try_push(&t);
        EvNode *root = NULL;
        if (RT_SETJMP(t.jb) == 0) {
            root = ev_parse_source(p, len, filename, mode);
            rt_try_pop(&t);
            rt_gc_imm_end();
        } else {
            rt_val exc = rt_try_caught(&t);
            rt_gc_imm_end();
            rt_raise_again(exc);
        }
        return ev_root_to_ast(root, mode);
    }

    if (mode == EV_MODE_EVAL) {
        while (len > 0 && (*p == ' ' || *p == '\t')) { p++; len--; }
    }
    EvCode *code = ev_compile_internal(p, len, filename, mode);
    return rt_val_obj(&code->hdr);
}

static const char *const ev_eval_pnames[] = { "source", "globals", "locals" };
static rt_val ev_eval_defaults[2];
static const rt_sig ev_eval_sig = { 1, 0, 0, 0, NULL, NULL, NULL };
static rt_func evf_eval = {
    .fn = ev_eval_impl,
    .name = "eval",
    .nparams = 3,
    .ndefaults = 2,
    .defaults = ev_eval_defaults,
    .pnames = ev_eval_pnames,
    .has_env = RT_FUNC_NOBIND,
    .sig = &ev_eval_sig
};

static const char *const ev_exec_pnames[] = { "source", "globals", "locals", "closure" };
static rt_val ev_exec_defaults[2];
static const uint8_t ev_exec_kwhas[] = { 1 };
static const rt_sig ev_exec_sig = { 1, 1, 0, 0, ev_exec_kwhas, NULL, NULL };
static rt_func evf_exec = {
    .fn = ev_exec_impl,
    .name = "exec",
    .nparams = 3,
    .ndefaults = 2,
    .defaults = ev_exec_defaults,
    .pnames = ev_exec_pnames,
    .has_env = RT_FUNC_NOBIND,
    .sig = &ev_exec_sig
};

static const char *const ev_compile_pnames[] = {
    "source", "filename", "mode", "flags", "dont_inherit", "optimize", "module", "_feature_version"
};
static rt_val ev_compile_defaults[3];
static const uint8_t ev_compile_kwhas[] = { 1, 1 };
static rt_val ev_compile_kwvals[2];
static const rt_sig ev_compile_sig = { 0, 2, 0, 0, ev_compile_kwhas, NULL, ev_compile_kwvals };
static rt_func evf_compile = {
    .fn = ev_compile_impl,
    .name = "compile",
    .nparams = 6,
    .ndefaults = 3,
    .defaults = ev_compile_defaults,
    .pnames = ev_compile_pnames,
    .has_env = RT_FUNC_NOBIND,
    .sig = &ev_compile_sig
};

static rt_atomic_u32 ev_fns_inited;
static void ev_init_fns(void)
{
    if (RT_ATOMIC_LOAD_ACQ(&ev_fns_inited)) return;
    bool mt = rt_mt_is_active();
    if (mt) rt_lock_acquire(&ev_init_lock);
    if (RT_ATOMIC_LOAD_ACQ(&ev_fns_inited)) {
        if (mt) rt_lock_release(&ev_init_lock);
        return;
    }
    ev_init_types();
    ev_eval_defaults[0] = rt_val_none();
    ev_eval_defaults[1] = rt_val_none();
    ev_exec_defaults[0] = rt_val_none();
    ev_exec_defaults[1] = rt_val_none();
    ev_compile_defaults[0] = rt_val_int(0);
    ev_compile_defaults[1] = rt_val_bool(false);
    ev_compile_defaults[2] = rt_val_int(-1);
    ev_compile_kwvals[0] = rt_val_none();
    ev_compile_kwvals[1] = rt_val_int(-1);
    RT_ATOMIC_STORE_REL(&ev_fns_inited, 1u);
    if (mt) rt_lock_release(&ev_init_lock);
}

rt_val rt_eval_fn_val(void)
{
    ev_init_fns();
    return rt_val_func(&evf_eval);
}

rt_val rt_exec_fn_val(void)
{
    ev_init_fns();
    return rt_val_func(&evf_exec);
}

rt_val rt_compile_fn_val(void)
{
    ev_init_fns();
    return rt_val_func(&evf_compile);
}

static bool ev_dyn_import(rt_str full, rt_val *out)
{
    ev_init_fns();
    rt_dict *mods = rt_sys_modules();
    rt_val existing;
    if (rt_dict_lookup(mods, rt_val_str(full), &existing)) { *out = existing; return true; }

    int64_t last_dot = -1;
    for (int64_t i = full.len - 1; i >= 0; i--) {
        if (full.p[i] == '.') { last_dot = i; break; }
    }
    rt_val parent_mod = rt_val_none();
    rt_str parent_name = { "", 0 };
    rt_str leaf = full;
    rt_list *search_dirs = rt_list_new();

    if (last_dot > 0) {
        parent_name = (rt_str){ full.p, last_dot };
        leaf = (rt_str){ full.p + last_dot + 1, full.len - last_dot - 1 };
        if (!rt_dict_lookup(mods, rt_val_str(parent_name), &parent_mod)) {
            if (!ev_dyn_import(parent_name, &parent_mod)) return false;
        }
        if (rt_dict_lookup(mods, rt_val_str(full), &existing)) { *out = existing; return true; }
        rt_val dflt = RT_VAL_DUMMY_INIT;
        rt_val ppath = rt_val_getattr_default(parent_mod, rt_name_c("__path__"), dflt);
        if (!rt_val_is_dummy(ppath)) {
            rt_iter it = rt_val_iter(ppath);
            rt_val item;
            while (rt_iter_next(&it, &item)) {
                if (rt_val_is_str(item)) rt_list_append(search_dirs, item);
            }
        } else {
            rt_val pfile = rt_val_getattr_default(parent_mod, rt_name_c("__file__"), dflt);
            if (rt_val_is_str(pfile) && rt_val_str_ptr(pfile)->len > 12 &&
                memcmp(rt_val_str_ptr(pfile)->p + rt_val_str_ptr(pfile)->len - 12, "/__init__.py", 12) == 0) {
                rt_list_append(search_dirs, rt_val_str(make_str(rt_val_str_ptr(pfile)->p, (size_t)(rt_val_str_ptr(pfile)->len - 12))));
            }
        }
    } else {
        rt_val sys_mod = rt_native_module("sys");
        rt_val sp = rt_val_getattr_default(sys_mod, rt_name_c("path"), rt_val_none());
        if (rt_val_is_list(sp)) {
            for (int64_t i = 0; i < rt_val_list_ptr(sp)->len; i++) {
                rt_val item = rt_list_item(rt_val_list_ptr(sp), i);
                if (rt_val_is_str(item)) rt_list_append(search_dirs, item);
            }
        }
        /* Fallback: derive stdlib/site-packages roots from loaded top-level modules' __file__ */
        for (int64_t i = 0; i < mods->nent; i++) {
            rt_val mk = mods->ent[i].key;
            rt_val mv = mods->ent[i].value;
            if (!rt_val_is_str(mk) || !rt_val_is_obj(mv)) continue;
            if (memchr(rt_val_str_ptr(mk)->p, '.', (size_t)rt_val_str_ptr(mk)->len) != NULL) continue;
            rt_val dflt = RT_VAL_DUMMY_INIT;
            rt_val mf = rt_val_getattr_default(mv, rt_name_c("__file__"), dflt);
            if (!rt_val_is_str(mf) || rt_val_str_ptr(mf)->len < 4) continue;
            rt_str fs = *rt_val_str_ptr(mf);
            int64_t slash = -1;
            for (int64_t j = fs.len - 1; j >= 0; j--) if (fs.p[j] == '/') { slash = j; break; }
            if (slash <= 0) continue;
            if (fs.len >= 12 && memcmp(fs.p + fs.len - 12, "/__init__.py", 12) == 0) {
                int64_t pslash = -1;
                for (int64_t j = slash - 1; j >= 0; j--) if (fs.p[j] == '/') { pslash = j; break; }
                if (pslash > 0) slash = pslash;
            }
            rt_val cand = rt_val_str(make_str(fs.p, (size_t)slash));
            bool seen = false;
            for (int64_t k = 0; k < search_dirs->len; k++) {
                if (rt_val_eq(rt_list_item(search_dirs, k), cand)) { seen = true; break; }
            }
            if (!seen) rt_list_append(search_dirs, cand);
        }
    }

    for (int64_t i = 0; i < search_dirs->len; i++) {
        rt_str dir = *rt_val_str_ptr(rt_list_item(search_dirs, i));
        for (int is_pkg = 1; is_pkg >= 0; is_pkg--) {
            size_t mark = g_sb.len;
            if (dir.len > 0) { sb_put(dir.p, (size_t)dir.len); sb_putc('/'); }
            sb_put(leaf.p, (size_t)leaf.len);
            rt_str pkg_dir = { NULL, 0 };
            if (is_pkg) {
                pkg_dir = make_str(g_sb.p + mark, g_sb.len - mark);
                sb_puts("/__init__.py");
            } else {
                sb_puts(".py");
            }
            rt_str fpath_raw = sb_take(mark);
            char *cpath = rt_alloc_atomic((size_t)fpath_raw.len + 1);
            if (fpath_raw.len > 0) memcpy(cpath, fpath_raw.p, (size_t)fpath_raw.len);
            cpath[fpath_raw.len] = '\0';
            rt_str fpath = { cpath, fpath_raw.len };
            FILE *fp = fopen(cpath, "rb");
            if (!fp) continue;
            if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); continue; }
            long fsz = ftell(fp);
            if (fsz < 0) { fclose(fp); continue; }
            rewind(fp);
            char *buf = rt_alloc_atomic((size_t)fsz + 1);
            size_t got = fsz > 0 ? fread(buf, 1, (size_t)fsz, fp) : 0;
            fclose(fp);
            buf[got] = '\0';

            rt_val mod = rt_mod_new(full);
            nm_set(rt_val_obj_ptr(mod), "__file__", rt_val_str(fpath));
            nm_set(rt_val_obj_ptr(mod), "__package__", rt_val_str(is_pkg ? full : parent_name));
            if (is_pkg) {
                rt_list *pl = rt_list_new();
                rt_list_append(pl, rt_val_str(pkg_dir));
                nm_set(rt_val_obj_ptr(mod), "__path__", rt_val_list(pl));
            }
            rt_dict_set(mods, rt_val_str(full), mod);
            rt_val mod_dict = rt_val_getattr(mod, rt_name_c("__dict__"));

            rt_try tr;
            rt_try_push(&tr);
            if (RT_SETJMP(tr.jb) == 0) {
                EvCode *code = ev_compile_internal(buf, (int64_t)got, fpath.p, EV_MODE_EXEC);
                rt_val eargs[4] = { rt_val_obj(&code->hdr), mod_dict, mod_dict, rt_val_none() };
                (void)ev_exec_impl(eargs, 4);
                rt_try_pop(&tr);
            } else {
                rt_val exc = rt_try_caught(&tr);
                rt_dict_delete(mods, rt_val_str(full));
                rt_raise_val(exc);
            }
            if (!rt_val_is_none(parent_mod)) {
                rt_val_setattr(parent_mod, rt_name_intern(leaf), mod);
            }
            rt_val final_mod;
            if (rt_dict_lookup(mods, rt_val_str(full), &final_mod)) *out = final_mod;
            else *out = mod;
            return true;
        }
    }
    return false;
}

static bool ev_hydrate_module_attr(rt_val mod, const rt_name *nm)
{
    if (!rt_val_is_obj(mod)) return false;
    rt_val dflt = RT_VAL_DUMMY_INIT;
    rt_val marker = rt_val_getattr_default(mod, rt_name_c("__canopy_hydrated__"), dflt);
    if (!rt_val_is_dummy(marker)) return false;
    rt_val fval = rt_val_getattr_default(mod, rt_name_c("__file__"), dflt);
    if (!rt_val_is_str(fval) || rt_val_str_ptr(fval)->len < 4) return false;
    char *cpath = rt_alloc_atomic((size_t)rt_val_str_ptr(fval)->len + 1);
    memcpy(cpath, rt_val_str_ptr(fval)->p, (size_t)rt_val_str_ptr(fval)->len);
    cpath[rt_val_str_ptr(fval)->len] = '\0';
    rt_str fpath = { cpath, rt_val_str_ptr(fval)->len };
    if (memcmp(cpath + fpath.len - 3, ".py", 3) != 0) return false;
    FILE *fp = fopen(cpath, "rb");
    if (!fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return false; }
    long fsz = ftell(fp);
    if (fsz < 0) { fclose(fp); return false; }
    rewind(fp);
    char *buf = rt_alloc_atomic((size_t)fsz + 1);
    size_t got = fsz > 0 ? fread(buf, 1, (size_t)fsz, fp) : 0;
    fclose(fp);
    buf[got] = '\0';

    nm_set(rt_val_obj_ptr(mod), "__canopy_hydrated__", rt_val_bool(1));
    rt_dict *scratch = rt_dict_new();
    rt_val mname = rt_val_getattr_default(mod, rt_name_c("__name__"), cstr_val(""));
    rt_val mpkg = rt_val_getattr_default(mod, rt_name_c("__package__"), cstr_val(""));
    rt_dict_set(scratch, cstr_val("__name__"), mname);
    rt_dict_set(scratch, cstr_val("__file__"), rt_val_str(fpath));
    rt_dict_set(scratch, cstr_val("__package__"), mpkg);
    rt_val sdict = rt_val_dict(scratch);
    rt_try tr;
    rt_try_push(&tr);
    if (RT_SETJMP(tr.jb) == 0) {
        EvCode *code = ev_compile_internal(buf, (int64_t)got, fpath.p, EV_MODE_EXEC);
        rt_val eargs[4] = { rt_val_obj(&code->hdr), sdict, sdict, rt_val_none() };
        (void)ev_exec_impl(eargs, 4);
        rt_try_pop(&tr);
    } else {
        (void)rt_try_caught(&tr);
        return false;
    }
    for (int64_t i = 0; i < scratch->nent; i++) {
        rt_val k = scratch->ent[i].key;
        if (!rt_val_is_str(k)) continue;
        const rt_name *kn = rt_name_intern(*rt_val_str_ptr(k));
        if (!rt_val_hasattr(mod, kn)) {
            rt_val_setattr(mod, kn, scratch->ent[i].value);
        }
    }
    return rt_val_hasattr(mod, nm);
}

void rt_reg_mod__eval(void)
{
    ev_init_fns();
    rt_eval_val_hook = rt_eval_fn_val;
    rt_exec_val_hook = rt_exec_fn_val;
    rt_compile_val_hook = rt_compile_fn_val;
    rt_dyn_import_hook = ev_dyn_import;
}
