/* Calls of functions with a general signature, and the call forms f(*xs, **d) (milestone F2; docs/DESIGN.md "Star arguments and signatures").
 * Included by rt.c after rt_obj.inc.
 *
 * A function whose rt_func has `sig` != NULL has at least one of: *args, **kwargs, keyword-only or positional-only parameters. Its thunk gets
 * ONE slot per parameter, in this order: the nparams positional parameters (the receiver of a method included), the sig->nkwonly keyword-only
 * parameters, the *args tuple (when sig->varargs), the **kwargs dict (when sig->varkw). A keyword-only parameter that has a default and was
 * not passed holds a value with tag RT_T_DUMMY: the thunk puts its default there. pnames names the positional and the keyword-only
 * parameters, in that order. bind_sig is CPython's initialize_locals, with its order of checks and its texts. */

rt_func *rt_func_new_sig(rt_val (*fn)(rt_val *args, int64_t nargs), const char *name, int64_t nparams, int64_t ndefaults, rt_val *defaults,
                         const char *const *pnames, const rt_sig *sig)
{
    rt_func *f = rt_func_new_pn(fn, name, nparams, ndefaults, defaults, pnames);
    f->sig = sig;
    return f;
}

/* CPython's _Py_CalculateSuggestions (Python/suggestions.c) for "got an unexpected keyword argument 'x'. Did you mean 'y'?": Levenshtein
 * distance over the UTF-8 bytes, a move costs 2, a change of case 1, at most a third of the characters may differ, the first best name wins. */
static char kw_lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c; }

static int64_t kw_lev(const char *a, size_t na, const char *b, size_t nb, int64_t maxc)
{
    while (na && nb && a[0] == b[0]) { a++; na--; b++; nb--; }
    while (na && nb && a[na - 1] == b[nb - 1]) { na--; nb--; }
    if (na == 0 || nb == 0) return (int64_t)(na + nb) * 2;
    if (na > 40 || nb > 40) return maxc + 1;
    if (nb < na) { const char *t = a; a = b; b = t; size_t n = na; na = nb; nb = n; }
    if ((int64_t)(nb - na) * 2 > maxc) return maxc + 1;
    int64_t buf[40];
    for (size_t i = 0; i < na; i++) buf[i] = (int64_t)(i + 1) * 2;
    int64_t result = 0;
    for (size_t bi = 0; bi < nb; bi++) {
        char code = b[bi];
        int64_t dist = (int64_t)bi * 2, minimum = INT64_MAX;
        result = dist;
        for (size_t i = 0; i < na; i++) {
            int64_t sub = dist + (code == a[i] ? 0 : kw_lower(code) == kw_lower(a[i]) ? 1 : 2);
            dist = buf[i];
            int64_t insdel = (result < dist ? result : dist) + 2;
            result = insdel < sub ? insdel : sub;
            buf[i] = result;
            if (result < minimum) minimum = result;
        }
        if (minimum > maxc) return maxc + 1;
    }
    return result;
}

static _Noreturn void kw_unexpected(const rt_func *fn, const char *bad, int64_t first)
{
    const char *name = fn->name ? fn->name : "?";
    int64_t nnamed = fn->nparams + (fn->sig ? fn->sig->nkwonly : 0);
    const char *best = NULL;
    size_t best_len = 0;
    int64_t bestd = INT64_MAX;
    size_t nb = strlen(bad);
    if (rt_func_has_pnames(fn) && nnamed - first < 750) {
        for (int64_t i = first; i < nnamed; i++) {
            const char *it;
            size_t it_len;
            if (!rt_func_pname_slice(fn, i, &it, &it_len)) break;
            if (it_len == nb && memcmp(it, bad, nb) == 0) continue;
            int64_t maxd = (int64_t)(nb + it_len + 3) * 2 / 6;
            if (bestd - 1 < maxd) maxd = bestd - 1;
            int64_t d = kw_lev(bad, nb, it, it_len, maxd);
            if (d > maxd) continue;
            if (!best || d < bestd) { best = it; best_len = it_len; bestd = d; }
        }
    }
    if (best) rt_fail_fmt("TypeError", "%s() got an unexpected keyword argument '%s'. Did you mean '%.*s'?", name, bad, (int)best_len, best);
    rt_fail_fmt("TypeError", "%s() got an unexpected keyword argument '%s'", name, bad);
}

static _Noreturn void sig_too_many(const rt_func *fn, int64_t npos, int64_t kwonly_given)
{
    int64_t required = fn->nparams - fn->ndefaults;
    char b[24];
    size_t mark = g_sb.len;
    sb_puts(fn->name ? fn->name : "?");
    sb_puts("() takes ");
    if (fn->ndefaults) { sb_puts("from "); sb_put(b, fmt_int(required, b)); sb_puts(" to "); }
    sb_put(b, fmt_int(fn->nparams, b));
    sb_puts(!fn->ndefaults && fn->nparams == 1 ? " positional argument but " : " positional arguments but ");
    sb_put(b, fmt_int(npos, b));
    if (kwonly_given > 0) {
        sb_puts(npos == 1 ? " positional argument (and " : " positional arguments (and ");
        sb_put(b, fmt_int(kwonly_given, b));
        sb_puts(kwonly_given == 1 ? " keyword-only argument)" : " keyword-only arguments)");
    }
    sb_puts(npos == 1 && kwonly_given == 0 ? " was given" : " were given");
    rt_fail_str("TypeError", sb_take(mark));
}

static rt_val *bind_sig(const rt_func *fn, rt_val *pos, int64_t npos, const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n, rt_val *sbuf, int64_t scap)
{
    const rt_sig *sg = fn->sig;
    if (sg->bind) return sg->bind(fn, pos, npos, kn, kv, nkw, out_n);
    const int64_t np = fn->nparams, nko = sg->nkwonly, nnamed = np + nko;
    const int64_t total = nnamed + (sg->varargs ? 1 : 0) + (sg->varkw ? 1 : 0);
    const char *name = fn->name ? fn->name : "?";
    if (nkw > 0 && !rt_func_has_pnames(fn)) rt_fail_fmt("TypeError", "%s() takes no keyword arguments", name);
    rt_val *full = (sbuf && total <= scap) ? sbuf : rt_alloc_kind((size_t)(total > 0 ? total : 1) * sizeof(rt_val), RT_GCK_VALS);
    bool set_buf[32];
    bool *set = nnamed <= 32 ? set_buf : rt_alloc_atomic((size_t)nnamed);
    if (nnamed > 0) memset(set, 0, (size_t)nnamed);
    for (int64_t i = 0; i < total; i++) full[i] = rt_val_dummy();
    rt_dict *kwd = sg->varkw ? rt_dict_new() : NULL;
    int64_t ncopy = npos < np ? npos : np;
    for (int64_t i = 0; i < ncopy; i++) { full[i] = pos[i]; set[i] = true; }
    int64_t slot = nnamed;
    if (sg->varargs) {
        int64_t extra = npos > np ? npos - np : 0;
        rt_tuple *t = rt_tuple_from(extra, pos + np);
        full[slot++] = rt_val_tuple(t);
    }
    if (kwd) full[slot] = rt_val_dict(kwd);
    if (full != sbuf) rt_gc_wb_range(full, (size_t)total * sizeof(rt_val));
    for (int64_t j = 0; j < nkw; j++) {
        int64_t idx = rt_func_pname_find(fn, sg->nposonly, nnamed, kn[j]);
        if (idx < 0) {
            if (kwd) { rt_dict_set(kwd, cstr_val(kn[j]), kv[j]); continue; }
            bool posonly_hit = false;
            for (int64_t j2 = 0; j2 < nkw && !posonly_hit; j2++)
                if (rt_func_pname_find(fn, 0, sg->nposonly, kn[j2]) >= 0) { posonly_hit = true; break; }
            if (posonly_hit) {
                size_t mark = g_sb.len;
                int k = 0;
                sb_puts(name);
                sb_puts("() got some positional-only arguments passed as keyword arguments: '");
                for (int64_t j2 = 0; j2 < nkw; j2++) {
                    if (rt_func_pname_find(fn, 0, sg->nposonly, kn[j2]) >= 0) {
                        if (k++) sb_puts(", ");
                        sb_puts(kn[j2]);
                    }
                }
                sb_putc('\'');
                rt_fail_str("TypeError", sb_take(mark));
            }
            kw_unexpected(fn, kn[j], sg->nposonly);
        }
        if (set[idx]) rt_fail_fmt("TypeError", "%s() got multiple values for argument '%s'", name, kn[j]);
        full[idx] = kv[j];
        set[idx] = true;
    }
    if (npos > np && !sg->varargs) {
        int64_t given = 0;
        for (int64_t i = np; i < nnamed; i++) if (set[i]) given++;
        sig_too_many(fn, npos, given);
    }
    int64_t required = np - fn->ndefaults;
    for (int64_t i = 0; i < required; i++) if (!set[i]) kw_missing(fn, set);
    for (int64_t i = required; i < np; i++) if (!set[i]) full[i] = fn->defaults[i - required];
    int64_t miss = 0;
    for (int64_t i = 0; i < nko; i++) if (!set[np + i] && !(sg->kwhasdef && sg->kwhasdef[i])) miss++;
    if (miss > 0) {
        char b[24];
        size_t mark = g_sb.len;
        sb_puts(name);
        sb_puts("() missing ");
        sb_put(b, fmt_int(miss, b));
        sb_puts(miss == 1 ? " required keyword-only argument: " : " required keyword-only arguments: ");
        int64_t k = 0;
        for (int64_t i = 0; i < nko; i++) {
            if (set[np + i] || (sg->kwhasdef && sg->kwhasdef[i])) continue;
            if (k > 0) sb_puts(miss == 2 ? " and " : k == miss - 1 ? ", and " : ", ");
            sb_putc('\'');
            const char *pn;
            size_t pl;
            if (rt_func_pname_slice(fn, np + i, &pn, &pl)) sb_put(pn, pl);
            else sb_putc('?');
            sb_putc('\'');
            k++;
        }
        rt_fail_str("TypeError", sb_take(mark));
    }
    if (sg->kwvals)                                         /* the defaults that a closure evaluated where it was made */
        for (int64_t i = 0; i < nko; i++) if (!set[np + i] && !rt_val_is_dummy(sg->kwvals[i])) full[np + i] = sg->kwvals[i];
    *out_n = total;
    return full;
}

/* ---------- f(*xs, **d) ---------- */

/* CPython names the callee `__main__.f` in the duplicate-keyword message of a `**` call */
static const char *callee_name(rt_val f)
{
    const char *n;
    bool user = true;
    if (rt_val_is_bound(f)) f = rt_val_bound_ptr(f)->fn;
    if (rt_val_is_func(f)) { n = rt_val_func_ptr(f)->name ? rt_val_func_ptr(f)->name : "?"; user = rt_val_func_ptr(f)->nparams >= 0; }
    else if (rt_val_is_class(f)) n = rt_val_class_ptr(f)->name;
    else n = tag_name(f);
    if (!user) return n;
    size_t len = strlen(n) + 10;
    char *b = rt_alloc_atomic(len);
    snprintf(b, len, "__main__.%s", n);
    return b;
}

static void rt_print_list(rt_list *l, rt_str sep, rt_str end)
{
    for (int64_t i = 0; i < l->len; i++) {
        if (i > 0) rt_write(sep);
        rt_write_val(rt_list_item(l, i));
    }
    rt_write(end);
}

void rt_print_file(rt_list *l, rt_str sep, rt_str end, rt_val file, rt_bool flush)
{
    if (rt_val_is_none(file)) {
        rt_print_list(l, sep, end);
        if (flush) out_flush();
        return;
    }
    for (int64_t i = 0; i < l->len; i++) {
        rt_val piece[1];
        if (i > 0) {
            piece[0] = rt_val_str(sep);
            rt_val_call_method(file, "write", piece, 1);
        }
        piece[0] = rt_val_str(rt_val_to_str(rt_list_item(l, i)));
        rt_val_call_method(file, "write", piece, 1);
    }
    rt_val e[1] = { rt_val_str(end) };
    rt_val_call_method(file, "write", e, 1);
    if (flush) rt_val_call_method(file, "flush", NULL, 0);
}

void rt_star_extend(rt_list *l, rt_val x)           /* the `*x` of a call: l.extend(x), with CPython's text for a non-iterable */
{
    switch (rt_val_tag(x)) {
    case RT_T_LIST: case RT_T_TUPLE: case RT_T_STR: case RT_T_DICT: case RT_T_VIEW: case RT_T_RANGE: case RT_T_SET: case RT_T_OBJ: case RT_T_BYTES: case RT_T_BYTEARRAY: case RT_T_MEMVIEW: break;
    default: rt_fail_fmt("TypeError", "Value after * must be an iterable, not %s", tag_name(x));
    }
    rt_list_extend(l, x);
}

/* A mapping that is not a dict: an instance whose class has `keys` (CPython's dict update falls back on m.keys() and m[key]). */
static bool map_has_keys(rt_val m)
{
    return rt_val_is_obj(m) && rt_val_hasattr(m, rt_name_c("keys"));
}

/* The keys of such a mapping, from m.keys(), in a fresh list. */
static rt_list *map_keys(rt_val m)
{
    rt_val ks = rt_val_call_method(m, "keys", NULL, 0);
    switch (rt_val_tag(ks)) {
    case RT_T_LIST: case RT_T_TUPLE: case RT_T_STR: case RT_T_DICT: case RT_T_VIEW: case RT_T_RANGE: case RT_T_SET: case RT_T_OBJ: case RT_T_BYTES: case RT_T_BYTEARRAY: case RT_T_MEMVIEW: break;
    default: rt_fail_fmt("TypeError", "%s.keys() must return an iterable, not %s", tag_name(m), tag_name(ks));
    }
    rt_list *l = rt_list_new();
    rt_list_extend(l, ks);
    return l;
}

void rt_dict_update_map(rt_dict *d, rt_val m)   /* the `**m` of a dict display: later keys replace the value and keep the first position */
{
    if (rt_val_is_dict(m)) {
        const rt_dict *s = rt_val_dict_ptr(m);
        for (int64_t i = 0; i < s->nent; i++) {
            const rt_dict_entry *e = &s->ent[i];
            if (rt_val_is_dummy(e->key)) continue;
            rt_dict_set(d, e->key, e->value);
        }
        return;
    }
    if (!map_has_keys(m)) rt_fail_fmt("TypeError", "'%s' object is not a mapping", tag_name(m));
    rt_list *ks = map_keys(m);
    for (int64_t i = 0; i < ks->len; i++) {
        rt_val k = rt_list_item(ks, i);
        rt_dict_set(d, k, rt_val_getitem(m, k));
    }
}

static void kwargs_put(rt_dict *d, rt_val key, rt_val value, rt_val callee)   /* one `**m` entry: a str key that d does not hold yet */
{
    if (!rt_val_is_str(key)) rt_fail("TypeError", "keywords must be strings");
    if (rt_dict_has(d, key))
        rt_fail_fmt("TypeError", "%s() got multiple values for keyword argument '%.*s'", callee_name(callee), (int)rt_val_str_ptr(key)->len, rt_val_str_ptr(key)->p);
    rt_dict_set(d, key, value);
}

void rt_kwargs_merge(rt_dict *d, rt_val m, rt_val callee)   /* the `**m` of a call: a dict, or an instance with keys() and __getitem__ */
{
    if (rt_val_is_dict(m)) {
        const rt_dict *s = rt_val_dict_ptr(m);
        for (int64_t i = 0; i < s->nent; i++) {
            const rt_dict_entry *e = &s->ent[i];
            if (rt_val_is_dummy(e->key)) continue;
            kwargs_put(d, e->key, e->value, callee);
        }
        return;
    }
    if (!map_has_keys(m)) rt_fail_fmt("TypeError", "Value after ** must be a mapping, not %s", tag_name(m));
    rt_list *ks = map_keys(m);
    for (int64_t i = 0; i < ks->len; i++) {
        rt_val k = rt_list_item(ks, i);
        kwargs_put(d, k, rt_val_getitem(m, k), callee);
    }
}

void rt_kwargs_set_c(rt_dict *d, const char *name, rt_val v, rt_val callee)   /* the `name=v` of a call, after a `**` */
{
    rt_val key = cstr_val(name);
    if (rt_dict_has(d, key)) rt_fail_fmt("TypeError", "%s() got multiple values for keyword argument '%s'", callee_name(callee), name);
    rt_dict_set(d, key, v);
}

rt_val rt_call_ex(rt_val f, rt_list *pos, rt_dict *kw)
{
    if (pos->len > 0 && pos->kind != RT_LIST_VAL) rt_list_box(pos);
    int64_t nkw = kw ? kw->len : 0;
    if (nkw == 0) return rt_val_call(f, pos->u.v, pos->len);
    const char *kn_buf[16];
    rt_val kv_buf[16];
    const char **kn = nkw <= 16 ? kn_buf : rt_alloc((size_t)nkw * sizeof(char *));
    rt_val *kv = nkw <= 16 ? kv_buf : rt_alloc((size_t)nkw * sizeof(rt_val));
    int64_t k = 0;
    for (int64_t i = 0; i < kw->nent; i++) {
        const rt_dict_entry *e = &kw->ent[i];
        if (rt_val_is_dummy(e->key)) continue;
        const rt_str *s = rt_val_str_ptr(e->key);
        char *c = rt_alloc_atomic((size_t)s->len + 1);
        memcpy(c, s->p, (size_t)s->len);
        c[s->len] = 0;
        kn[k] = c;
        kv[k] = e->value;
        k++;
    }
    return rt_call_kw(f, pos->u.v, pos->len, kn, kv, nkw);
}
