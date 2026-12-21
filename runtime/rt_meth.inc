/* canopy runtime, part 5: the methods and attributes of the builtin types (list, tuple, dict, str, int, bool, float) on a tagged
 * receiver. Included by rt.c after rt_val.inc and before rt_obj.inc. Reached through rt_val_call_method (a call of the name) and
 * builtin_member (getattr / hasattr / a method read as a value). Every method here matches CPython 3.15 for the values the runtime has
 * (64-bit ints, no bytes, no sets). The names that CPython has and this file does not implement are the "known" names (list_methods ...
 * in rt_val.inc, int_known ...): the checker rejects every form that could reach one, the runtime check stays as a defensive abort. */

/* ---------- names ---------- */

static const char *const int_known[] = { "as_integer_ratio", "bit_count", "bit_length", "conjugate", "denominator", "from_bytes", "imag", "is_integer", "numerator", "real", "to_bytes", NULL };
static const char *const float_known[] = { "as_integer_ratio", "conjugate", "from_number", "fromhex", "hex", "imag", "is_integer", "real", NULL };
static const char *const complex_known[] = { "conjugate", "from_number", "imag", "real", NULL };
static const char *const range_known[] = { "count", "index", "start", "step", "stop", NULL };      /* a range is never a value of an accepted program */
static const char *const view_known[] = { "isdisjoint", "mapping", NULL };

static const char *const list_impl[] = { "__contains__", "__delitem__", "__getitem__", "__iter__", "__len__", "__setitem__", "append", "clear", "copy", "count", "extend", "index", "insert", "pop", "remove", "reverse", "sort", NULL };
static const char *const tuple_impl[] = { "__contains__", "__getitem__", "__iter__", "__len__", "count", "index", NULL };
static const char *const dict_impl[] = { "__contains__", "__delitem__", "__getitem__", "__iter__", "__len__", "__setitem__", "clear", "copy", "fromkeys", "get", "items", "keys", "pop", "popitem", "setdefault", "update", "values", NULL };
static const char *const str_impl[] = {
    "__contains__", "__eq__", "__getitem__", "__iter__", "__len__", "capitalize", "casefold", "center", "count", "encode", "endswith", "expandtabs", "find", "format", "index", "isalnum", "isalpha", "isascii", "isdecimal",
    "isdigit", "isidentifier", "islower", "isnumeric", "isprintable", "isspace", "istitle", "isupper", "join", "ljust", "lower", "lstrip",
    "maketrans", "partition", "removeprefix", "removesuffix", "replace", "rfind", "rindex", "rjust", "rpartition", "rsplit", "rstrip", "split",
    "splitlines", "startswith", "strip", "swapcase", "title", "translate", "upper", "zfill", NULL };
static const char *const int_impl[] = { "as_integer_ratio", "bit_count", "bit_length", "conjugate", "is_integer", NULL };
static const char *const float_impl[] = { "as_integer_ratio", "conjugate", "is_integer", NULL };
static const char *const complex_impl[] = { "conjugate", NULL };

static const char *const set_impl[] = {
    "__contains__", "__iter__", "__len__", "add", "clear", "copy", "difference", "difference_update", "discard", "intersection", "intersection_update",
    "isdisjoint", "issubset", "issuperset", "pop", "remove", "symmetric_difference", "symmetric_difference_update", "union", "update", NULL };
static const char *const frozenset_impl[] = {
    "__contains__", "__iter__", "__len__", "copy", "difference", "intersection", "isdisjoint", "issubset", "issuperset", "symmetric_difference", "union", NULL };
static const char *const range_impl[] = { "__contains__", "__getitem__", "__iter__", "__len__", "count", "index", NULL };
static const char *const bytes_impl[] = {
    "__contains__", "__getitem__", "__iter__", "__len__", "capitalize", "center", "count", "decode", "endswith", "expandtabs", "find", "hex", "index",
    "isalnum", "isalpha", "isascii", "isdigit", "islower", "isspace", "istitle", "isupper", "join", "ljust", "lower", "lstrip",
    "partition", "removeprefix", "removesuffix", "replace", "rfind", "rindex", "rjust", "rpartition", "rsplit", "rstrip", "split",
    "splitlines", "startswith", "strip", "swapcase", "title", "translate", "upper", "zfill", NULL };
static const char *const bytearray_impl[] = {
    "__contains__", "__delitem__", "__getitem__", "__iter__", "__len__", "__setitem__", "append", "capitalize", "center", "clear", "copy", "count",
    "decode", "endswith", "expandtabs", "extend", "find", "hex", "index", "insert", "isalnum", "isalpha", "isascii", "isdigit", "islower",
    "isspace", "istitle", "isupper", "join", "ljust", "lower", "lstrip", "partition", "pop", "remove", "removeprefix", "removesuffix",
    "replace", "reverse", "rfind", "rindex", "rjust", "rpartition", "rsplit", "rstrip", "split", "splitlines", "startswith", "strip",
    "swapcase", "take_bytes", "title", "translate", "upper", "zfill", NULL };

static const char *const view_impl[] = { "__contains__", "__iter__", "__len__", NULL };

enum {
    BM_M_LIST       = 1u << 0,
    BM_M_DICT       = 1u << 1,
    BM_M_STR        = 1u << 2,
    BM_M_TUPLE      = 1u << 3,
    BM_M_SET        = 1u << 4,
    BM_M_FROZENSET  = 1u << 5,
    BM_M_RANGE      = 1u << 6,
    BM_M_BYTES      = 1u << 7,
    BM_M_BYTEARRAY  = 1u << 8,
    BM_M_VIEW       = 1u << 9,
    BM_M_VAL_VIEW   = 1u << 10,
    BM_M_INT        = 1u << 11,
    BM_M_FLOAT      = 1u << 12,
    BM_M_COMPLEX    = 1u << 13,
    BM_M_NONE       = 1u << 14,
    BM_M_OBJ_DUNDER = 1u << 15
};

static uint32_t bm_type_bit(int tag, int frozen)
{
    switch (tag) {
    case RT_T_LIST: return BM_M_LIST;
    case RT_T_DICT: return BM_M_DICT;
    case RT_T_STR: return BM_M_STR;
    case RT_T_TUPLE: return BM_M_TUPLE;
    case RT_T_SET: return frozen ? BM_M_FROZENSET : BM_M_SET;
    case RT_T_RANGE: return BM_M_RANGE;
    case RT_T_BYTES: return BM_M_BYTES;
    case RT_T_BYTEARRAY: return BM_M_BYTEARRAY;
    case RT_T_VIEW: return BM_M_VIEW;
    case RT_T_INT: case RT_T_BOOL: case RT_T_BIG: return BM_M_INT;
    case RT_T_FLOAT: return BM_M_FLOAT;
    case RT_T_COMPLEX: return BM_M_COMPLEX;
    case RT_T_NONE: return BM_M_NONE;
    default: return 0u;
    }
}

static inline uint32_t bm_val_bit(rt_val v)
{
    if (rt_val_is_view(v)) return rt_val_view_ptr(v)->kind == RT_VIEW_VALUES ? BM_M_VAL_VIEW : BM_M_VIEW;
    return bm_type_bit(rt_val_tag(v), rt_val_is_set(v) ? rt_val_set_ptr(v)->frozen : 0);
}

#define IS(s) (strcmp(name, (s)) == 0)

/* a data attribute: real, imag, numerator, denominator of an int / bool / float */
static bool builtin_data_attr_bm(rt_val recv, uint16_t bid, rt_val *out)
{
    switch (rt_val_tag(recv)) {
    case RT_T_INT: case RT_T_BOOL: case RT_T_BIG:
        if (bid == RT_BM_real || bid == RT_BM_numerator) { *out = rt_val_is_big(recv) ? recv : rt_val_int(rt_val_i48(recv)); return true; }
        if (bid == RT_BM_imag) { *out = rt_val_int(0); return true; }
        if (bid == RT_BM_denominator) { *out = rt_val_int(1); return true; }
        return false;
    case RT_T_FLOAT:
        if (bid == RT_BM_real) { *out = recv; return true; }
        if (bid == RT_BM_imag) { *out = rt_val_float(0.0); return true; }
        return false;
    case RT_T_COMPLEX:
        if (bid == RT_BM_real) { *out = rt_val_float(rt_val_complex_ptr(recv)->re); return true; }
        if (bid == RT_BM_imag) { *out = rt_val_float(rt_val_complex_ptr(recv)->im); return true; }
        return false;
    case RT_T_RANGE: {                                     /* range.start, .stop, .step: an int of any size (a bound beyond int64 is in big[]) */
        const rt_range *rg = rt_val_range_ptr(recv);
        int k = bid == RT_BM_start ? 0 : bid == RT_BM_stop ? 1 : bid == RT_BM_step ? 2 : -1;
        if (k < 0) return false;
        *out = rg->big ? rg->big[k] : rt_val_int(k == 0 ? rg->start : k == 1 ? rg->stop : rg->step);
        return true;
    }
    case RT_T_MEMVIEW: {                                   /* the attributes of a one-dimensional memoryview of bytes */
        const rt_bytes *mv = rt_val_bytes_ptr(recv);
        int isz = mv->itemsize ? mv->itemsize : 1;
        char fc = mv->fmt ? mv->fmt : 'B';
        switch (bid) {
        case RT_BM_nbytes: *out = rt_val_int(mv->len * isz); return true;
        case RT_BM_readonly: *out = rt_val_bool(mv->ro ? 1 : 0); return true;
        case RT_BM_itemsize: *out = rt_val_int(isz); return true;
        case RT_BM_ndim: *out = rt_val_int(1); return true;
        case RT_BM_format: *out = rt_val_str(make_str(&fc, 1)); return true;
        case RT_BM_contiguous: case RT_BM_c_contiguous: case RT_BM_f_contiguous:
            *out = rt_val_bool(mv->len == 1 || mv->stride == isz); return true;
        case RT_BM_shape: case RT_BM_strides: {
            rt_val dim = rt_val_int(bid == RT_BM_shape ? mv->len : mv->stride);
            *out = rt_val_tuple(rt_tuple_from(1, &dim));
            return true;
        }
        default: return false;
        }
    }
    default: return false;
    }
}

/* ---------- bound builtin methods as values: x.count, [].append, 'a'.join ---------- */

#define BM_NAMES(X) \
    X(__contains__) X(__delitem__) X(__eq__) X(__getitem__) X(__iter__) X(__len__) X(__setitem__) \
    X(add) X(discard) X(append) X(as_integer_ratio) X(bit_count) X(bit_length) X(center) X(clear) X(conjugate) X(copy) X(count) X(decode) X(endswith) X(expandtabs) \
    X(extend) X(fromkeys) X(find) X(format) X(get) X(index) X(insert) X(is_integer) X(isascii) X(isspace) X(items) X(join) X(keys) X(ljust) X(lower) \
    X(lstrip) X(partition) X(pop) X(popitem) X(remove) X(removeprefix) X(removesuffix) X(replace) X(reverse) X(rfind) X(rindex) X(rjust) \
    X(rpartition) X(rsplit) X(rstrip) X(setdefault) X(sort) X(split) X(splitlines) X(startswith) X(strip) X(update) X(upper) X(values) X(zfill) \
    X(capitalize) X(casefold) X(difference) X(difference_update) X(encode) X(hex) X(intersection) X(intersection_update) X(isalnum) X(isalpha) \
    X(isdecimal) X(isdigit) X(isdisjoint) X(isidentifier) X(islower) X(isnumeric) X(isprintable) X(issubset) X(issuperset) X(istitle) X(isupper) \
    X(maketrans) X(swapcase) X(symmetric_difference) X(symmetric_difference_update) X(take_bytes) X(title) X(translate) X(union)

typedef struct { rt_func *fn; uint32_t impl_mask; uint32_t known_mask; uint32_t dunder_mask; } bm_desc;
#define BM_DESC_CAP 256u
static bm_desc bm_descs[BM_DESC_CAP];
static const rt_name *bm_names[RT_BM_NAMED_COUNT];
static uint16_t bm_desc_count = RT_BM_NAMED_COUNT;
bool bm_tab_ready;

#define BM_DEFINE(id) \
    static rt_val bm_##id##_thunk(rt_val *a, int64_t n) { if (n < 1) rt_fail("TypeError", "descriptor '" #id "' needs an argument"); return rt_val_call_method_nm(a[0], bm_names[RT_BM_##id], a + 1, n - 1); } \
    static rt_func bm_##id##_func = { bm_##id##_thunk, #id, -1, 0, NULL, NULL, RT_VAL_INT_INIT(0), 0, NULL, 0, NULL, 0 };
BM_NAMES(BM_DEFINE)

static void bm_reg_named(uint16_t bid, const char *name, rt_func *fn)
{
    rt_name *nm = (rt_name *)rt_name_c(name);
    nm->bm = bid;
    bm_names[bid] = nm;
    if (fn) bm_descs[bid].fn = fn;
}

static uint16_t bm_intern_slot(const char *name)
{
    rt_name *nm = (rt_name *)rt_name_c(name);
    if (nm->bm == 0 && bm_desc_count < BM_DESC_CAP) nm->bm = bm_desc_count++;
    return nm->bm;
}

static void bm_mark_list(const char *const *list, uint32_t bit, int field)
{
    for (; *list; list++) {
        uint16_t bid = bm_intern_slot(*list);
        if (!bid) continue;
        if (field == 0) bm_descs[bid].impl_mask |= bit;
        else if (field == 1) bm_descs[bid].known_mask |= bit;
        else bm_descs[bid].dunder_mask |= bit;
    }
}

void bm_tab_init(void)
{
    if (bm_tab_ready) return;
    bm_tab_ready = true;
    bm_reg_named(RT_BM_real, "real", NULL);
    bm_reg_named(RT_BM_imag, "imag", NULL);
    bm_reg_named(RT_BM_numerator, "numerator", NULL);
    bm_reg_named(RT_BM_denominator, "denominator", NULL);
    bm_reg_named(RT_BM_start, "start", NULL);
    bm_reg_named(RT_BM_stop, "stop", NULL);
    bm_reg_named(RT_BM_step, "step", NULL);
    bm_reg_named(RT_BM_nbytes, "nbytes", NULL);
    bm_reg_named(RT_BM_readonly, "readonly", NULL);
    bm_reg_named(RT_BM_itemsize, "itemsize", NULL);
    bm_reg_named(RT_BM_ndim, "ndim", NULL);
    bm_reg_named(RT_BM_contiguous, "contiguous", NULL);
    bm_reg_named(RT_BM_c_contiguous, "c_contiguous", NULL);
    bm_reg_named(RT_BM_f_contiguous, "f_contiguous", NULL);
    bm_reg_named(RT_BM_shape, "shape", NULL);
    bm_reg_named(RT_BM_strides, "strides", NULL);
    bm_reg_named(RT_BM___index__, "__index__", NULL);
    bm_reg_named(RT_BM_to_bytes, "to_bytes", NULL);
#define BM_INS(id) bm_reg_named(RT_BM_##id, #id, &bm_##id##_func);
    BM_NAMES(BM_INS)
#undef BM_INS
    bm_mark_list(list_impl, BM_M_LIST, 0);
    bm_mark_list(dict_impl, BM_M_DICT, 0);
    bm_mark_list(str_impl, BM_M_STR, 0);
    bm_mark_list(tuple_impl, BM_M_TUPLE, 0);
    bm_mark_list(set_impl, BM_M_SET, 0);
    bm_mark_list(frozenset_impl, BM_M_FROZENSET, 0);
    bm_mark_list(range_impl, BM_M_RANGE, 0);
    bm_mark_list(bytes_impl, BM_M_BYTES, 0);
    bm_mark_list(bytearray_impl, BM_M_BYTEARRAY, 0);
    bm_mark_list(view_impl, BM_M_VIEW | BM_M_VAL_VIEW, 0);
    bm_mark_list(int_impl, BM_M_INT, 0);
    bm_mark_list(float_impl, BM_M_FLOAT, 0);
    bm_mark_list(complex_impl, BM_M_COMPLEX, 0);

    bm_mark_list(list_methods, BM_M_LIST, 1);
    bm_mark_list(dict_methods, BM_M_DICT, 1);
    bm_mark_list(str_methods, BM_M_STR, 1);
    bm_mark_list(tuple_methods, BM_M_TUPLE, 1);
    bm_mark_list(int_known, BM_M_INT, 1);
    bm_mark_list(float_known, BM_M_FLOAT, 1);
    bm_mark_list(complex_known, BM_M_COMPLEX, 1);
    bm_mark_list(range_known, BM_M_RANGE, 1);
    bm_mark_list(view_known, BM_M_VIEW | BM_M_VAL_VIEW, 1);

    bm_mark_list(dunder_object, BM_M_OBJ_DUNDER, 2);
    bm_mark_list(dunder_int, BM_M_INT, 2);
    bm_mark_list(dunder_float, BM_M_FLOAT, 2);
    bm_mark_list(dunder_str, BM_M_STR, 2);
    bm_mark_list(dunder_list, BM_M_LIST, 2);
    bm_mark_list(dunder_tuple, BM_M_TUPLE, 2);
    bm_mark_list(dunder_dict, BM_M_DICT, 2);
    bm_mark_list(dunder_none, BM_M_NONE, 2);
    bm_mark_list(dunder_set_view, BM_M_VIEW, 2);
    bm_mark_list(dunder_values_view, BM_M_VAL_VIEW, 2);
}

static rt_func *bm_find(const char *name)
{
    if (!bm_tab_ready) bm_tab_init();
    uint16_t bid = rt_name_c(name)->bm;
    return bid ? bm_descs[bid].fn : NULL;
}

/* 0: CPython has no such attribute; 1: implemented (*out is the value or the bound method); 2: CPython has it, this runtime does not */
int builtin_member_nm(rt_val recv, const rt_name *nm, rt_val *out)
{
    if (!bm_tab_ready) bm_tab_init();
    uint16_t bid = nm->bm;
    if (bid == 0) return 0;
    if (bid <= RT_BM_DATA_LAST && builtin_data_attr_bm(recv, bid, out)) return 1;
    uint32_t bit = bm_val_bit(recv);
    const bm_desc *d = &bm_descs[bid];
    if (d->impl_mask & bit) { *out = rt_bound_new(recv, rt_val_func(d->fn)); return 1; }
    if ((d->known_mask & bit) || (d->dunder_mask & (bit | BM_M_OBJ_DUNDER))) return 2;
    return 0;
}

bool builtin_is_known_bm(rt_val recv, uint16_t bid)
{
    if (bid == 0) return false;
    uint32_t bit = bm_val_bit(recv);
    return (bm_descs[bid].known_mask & bit) != 0u;
}

bool builtin_type_method_by_tag_nm(int tag, int frozen, const rt_name *nm, rt_val *out)
{
    if (tag == RT_T_BOOL || tag == RT_T_BIG || tag == RT_T_VIEW) return false;
    if (!bm_tab_ready) bm_tab_init();
    uint16_t bid = nm->bm;
    if (bid == 0) return false;
    uint32_t bit = bm_type_bit(tag, frozen);
    if (!bit) return false;
    const bm_desc *d = &bm_descs[bid];
    if (!(d->impl_mask & bit)) return false;
    *out = rt_val_func(d->fn);
    return true;
}

bool builtin_pl_has_method_nm(int tag, int frozen, const rt_name *nm)
{
    if (!bm_tab_ready) bm_tab_init();
    uint16_t bid = nm->bm;
    if (bid == 0 || (tag == RT_T_BYTEARRAY && bid == RT_BM_take_bytes)) return false;
    uint32_t bit = bm_type_bit(tag, frozen);
    return (bm_descs[bid].impl_mask & bit) != 0u;
}

/* ---------- argument helpers ---------- */

static void need_args(const char *type, const char *name, int64_t n, int64_t lo, int64_t hi)
{
    if (n >= lo && n <= hi) return;
    if (lo == hi && lo == 0) rt_fail_fmt("TypeError", "%s.%s() takes no arguments (%lld given)", type, name, (long long)n);
    if (lo == hi && lo == 1) rt_fail_fmt("TypeError", "%s.%s() takes exactly one argument (%lld given)", type, name, (long long)n);
    if (strcmp(type, "str") == 0 && (strcmp(name, "split") == 0 || strcmp(name, "rsplit") == 0 || strcmp(name, "splitlines") == 0 ||
                                     strcmp(name, "expandtabs") == 0 || strcmp(name, "replace") == 0)) {      /* keyword-capable: CPython's other wording */
        if (n < lo) rt_fail_fmt("TypeError", "%s() takes at least %lld positional argument%s (%lld given)", name, (long long)lo, lo == 1 ? "" : "s", (long long)n);
        rt_fail_fmt("TypeError", "%s() takes at most %lld argument%s (%lld given)", name, (long long)hi, hi == 1 ? "" : "s", (long long)n);
    }
    int64_t want = n < lo ? lo : hi;
    rt_fail_fmt("TypeError", "%s expected %s%lld argument%s, got %lld", name, lo == hi ? "" : n < lo ? "at least " : "at most ", (long long)want, want == 1 ? "" : "s", (long long)n);
}

static int64_t arg_index(rt_val v)                                  /* an int, a bool, or __index__ */
{
    rt_val idx;
    if (rt_obj_try_index(v, &idx)) v = idx;
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return rt_val_i48(v);
    if (rt_val_is_big(v)) {
        rt_int i;
        if (rt_big_to_i64(v, &i)) return i;
        rt_big_index_fail(1);
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

static bool arg_slice_index(rt_val v, int64_t *out)                 /* None: absent */
{
    if (rt_val_is_none(v)) return false;
    rt_val idx;
    if (rt_obj_try_index(v, &idx)) v = idx;
    if (rt_val_is_int(v) || rt_val_is_bool(v)) { *out = rt_val_i48(v); return true; }
    if (rt_val_is_big(v)) { *out = rt_val_big_ptr(v)->neg ? -INT64_MAX : INT64_MAX; return true; }
    rt_fail("TypeError", "slice indices must be integers or have an __index__ method");
}

/* the type name in the "argument 1 must be str, not X" texts of Argument Clinic: None is spelled "None" (not "NoneType") */
static const char *arg_tname(rt_val v) { return rt_val_is_none(v) ? "None" : tag_name(v); }

static rt_str arg_str(rt_val v, const char *who)
{
    if (!rt_unwrap_str(&v)) rt_fail_fmt("TypeError", who, arg_tname(v));     /* who: a message with one %s for the type name */
    return *rt_val_str_ptr(v);
}

static rt_str arg_str_sub(rt_val v, const char *name)                     /* the substring argument of count, find, index, ... */
{
    if (!rt_unwrap_str(&v)) rt_fail_fmt("TypeError", "%s() argument 1 must be str, not %s", name, arg_tname(v));
    return *rt_val_str_ptr(v);
}

static rt_val none_val(void) { return rt_val_none(); }

/* ---------- str primitives ---------- */

static bool cp_space(uint32_t c)                                    /* Py_UNICODE_ISSPACE */
{
    if (c < 0x80) return c == ' ' || (c >= 9 && c <= 13) || (c >= 0x1c && c <= 0x1f);
    return c == 0x85 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}

static uint32_t cp_at(rt_str s, int64_t i, int *w) { return u8_decode((const unsigned char *)s.p + i, w); }

static uint32_t cp_before(rt_str s, int64_t end, int64_t *start)    /* the code point that ends at byte offset end */
{
    int64_t i = end - 1;
    while (i > 0 && ((unsigned char)s.p[i] & 0xC0) == 0x80) i--;
    int w;
    *start = i;
    return cp_at(s, i, &w);
}

static int64_t off_to_cp(rt_str s, int64_t off)
{
    int64_t k = 0;
    for (int64_t i = 0; i < off; i++) if (((unsigned char)s.p[i] & 0xC0) != 0x80) k++;
    return k;
}

static int64_t cp_off(rt_str s, int64_t ncp, int64_t k) { return s.len == ncp ? k : cp_to_off(s, k); }

static int64_t bfind(const char *h, int64_t hl, const char *n, int64_t nl)
{
    if (nl == 0) return 0;
    if (nl > hl) return -1;
    const char *end = h + hl - nl + 1;
    for (const char *p = h; p < end; p++) {
        p = memchr(p, n[0], (size_t)(end - p));
        if (!p) return -1;
        if (memcmp(p, n, (size_t)nl) == 0) return p - h;
    }
    return -1;
}

static int64_t brfind(const char *h, int64_t hl, const char *n, int64_t nl)
{
    if (nl == 0) return hl;
    for (int64_t i = hl - nl; i >= 0; i--) if (h[i] == n[0] && memcmp(h + i, n, (size_t)nl) == 0) return i;
    return -1;
}

static void adjust_range(int64_t len, bool hs, int64_t a, bool he, int64_t b, int64_t *ps, int64_t *pe)   /* ADJUST_INDICES */
{
    int64_t st = hs ? a : 0, en = he ? b : len;
    if (en > len) en = len;
    else if (en < 0) { en += len; if (en < 0) en = 0; }
    if (st < 0) { st += len; if (st < 0) st = 0; }
    *ps = st;
    *pe = en;
}

static rt_val str_piece(rt_str s, int64_t a, int64_t b) { return rt_val_str((rt_str){ s.p + a, b - a }); }

static void list_reverse_items(rt_list *l)
{
    if (l->kind == RT_LIST_INT) {
        for (int64_t i = 0, j = l->len - 1; i < j; i++, j--) { rt_int t = l->u.i[i]; l->u.i[i] = l->u.i[j]; l->u.i[j] = t; }
    } else if (l->kind == RT_LIST_VAL) {
        for (int64_t i = 0, j = l->len - 1; i < j; i++, j--) { rt_val t = l->u.v[i]; l->u.v[i] = l->u.v[j]; l->u.v[j] = t; }
        if (l->len > 1) rt_gc_wb_buf_range(l->u.v, (size_t)l->cap * sizeof(rt_val), l->u.v, (size_t)l->len * sizeof(rt_val));
    }
}

/* the optional (start, end) of find, index, count, startswith: args[first..] */
static void range_args(rt_val *args, int64_t nargs, int64_t first, bool *hs, int64_t *a, bool *he, int64_t *b)
{
    *hs = *he = false;
    *a = *b = 0;
    if (nargs > first) *hs = arg_slice_index(args[first], a);
    if (nargs > first + 1) *he = arg_slice_index(args[first + 1], b);
}

/* the code point index of the first (last: rev) occurrence of sub in s[start:end], -1 when absent */
static int64_t str_search(rt_str s, rt_str sub, rt_val *args, int64_t nargs, bool rev)
{
    bool hs, he;
    int64_t a, b, n = str_ncp(s), st, en;
    range_args(args, nargs, 1, &hs, &a, &he, &b);
    adjust_range(n, hs, a, he, b, &st, &en);
    if (en - st < rt_str_len(sub)) return -1;
    int64_t bs = cp_off(s, n, st), be = cp_off(s, n, en);
    int64_t pos = rev ? brfind(s.p + bs, be - bs, sub.p, sub.len) : bfind(s.p + bs, be - bs, sub.p, sub.len);
    if (pos < 0) return -1;
    return s.len == n ? bs + pos : off_to_cp(s, bs + pos);
}

static int64_t str_count(rt_str s, rt_str sub, rt_val *args, int64_t nargs)
{
    bool hs, he;
    int64_t a, b, n = str_ncp(s), st, en;
    range_args(args, nargs, 1, &hs, &a, &he, &b);
    adjust_range(n, hs, a, he, b, &st, &en);
    if (en - st < rt_str_len(sub)) return 0;
    if (sub.len == 0) return en - st + 1;
    int64_t bs = cp_off(s, n, st), be = cp_off(s, n, en), pos = bs, cnt = 0;
    for (;;) {
        int64_t p = bfind(s.p + pos, be - pos, sub.p, sub.len);
        if (p < 0) break;
        cnt++;
        pos += p + sub.len;
    }
    return cnt;
}

static bool tail_match(rt_str s, rt_str sub, rt_val *args, int64_t nargs, bool ends)
{
    bool hs, he;
    int64_t a, b, n = str_ncp(s), st, en;
    range_args(args, nargs, 1, &hs, &a, &he, &b);
    adjust_range(n, hs, a, he, b, &st, &en);
    if (en - st < rt_str_len(sub)) return false;
    int64_t bs = cp_off(s, n, st), be = cp_off(s, n, en);
    if (be - bs < sub.len) return false;
    return sub.len == 0 || memcmp(ends ? s.p + be - sub.len : s.p + bs, sub.p, (size_t)sub.len) == 0;
}

static bool str_affix(rt_str s, rt_val *args, int64_t nargs, bool ends)
{
    const char *who = ends ? "endswith" : "startswith";
    rt_val a0 = args[0];
    if (rt_val_is_obj(a0) && rt_cls_ops) rt_cls_ops->pl_unwrap_tag(&a0, RT_T_TUPLE);
    if (rt_val_is_tuple(a0)) {
        rt_tuple *t = rt_val_tuple_ptr(a0);
        for (int64_t i = 0; i < t->len; i++) {
            rt_val it = t->items[i];
            if (!rt_unwrap_str(&it)) rt_fail_fmt("TypeError", "tuple for %s must only contain str, not %s", who, tag_name(it));
            if (tail_match(s, *rt_val_str_ptr(it), args, nargs, ends)) return true;
        }
        return false;
    }
    if (!rt_unwrap_str(&a0)) rt_fail_fmt("TypeError", "%s first arg must be str or a tuple of str, not %s", who, tag_name(a0));
    return tail_match(s, *rt_val_str_ptr(a0), args, nargs, ends);
}

static rt_str str_replace(rt_str s, rt_str old, rt_str nw, int64_t count)
{
    if (count == 0) return s;
    size_t mark = g_sb.len;
    if (old.len == 0) {
        int64_t done = 0, i = 0;
        for (;;) {
            if (count < 0 || done < count) { sb_put(nw.p, (size_t)nw.len); done++; }
            else { sb_put(s.p + i, (size_t)(s.len - i)); break; }
            if (i >= s.len) break;
            int w = u8_lead_len((unsigned char)s.p[i]);
            sb_put(s.p + i, (size_t)w);
            i += w;
        }
        return sb_take(mark);
    }
    int64_t pos = 0, done = 0;
    while (count < 0 || done < count) {
        int64_t p = bfind(s.p + pos, s.len - pos, old.p, old.len);
        if (p < 0) break;
        sb_put(s.p + pos, (size_t)p);
        sb_put(nw.p, (size_t)nw.len);
        pos += p + old.len;
        done++;
    }
    if (done == 0) return s;
    sb_put(s.p + pos, (size_t)(s.len - pos));
    return sb_take(mark);
}

static rt_str str_join(rt_str sep, rt_val iterable)
{
    if (IS_INTLIKE(iterable) || rt_val_is_float(iterable) || rt_val_is_none(iterable)) rt_fail("TypeError", "can only join an iterable");
    rt_iter it = rt_val_iter(iterable);
    size_t mark = g_sb.len;
    rt_val v;
    int64_t i = 0;
    while (rt_iter_next(&it, &v)) {
        if (rt_val_is_obj(v) && rt_cls_ops) rt_cls_ops->pl_unwrap_tag(&v, RT_T_STR);      /* an instance of a str subclass joins as its value */
        if (!rt_val_is_str(v)) {
            g_sb.len = mark;
            rt_fail_fmt("TypeError", "sequence item %lld: expected str instance, %s found", (long long)i, tag_name(v));
        }
        if (i++ > 0) sb_put(sep.p, (size_t)sep.len);
        sb_put(rt_val_str_ptr(v)->p, (size_t)rt_val_str_ptr(v)->len);
    }
    return sb_take(mark);
}

static rt_val str_split_ws(rt_str s, int64_t maxsplit, bool rev)
{
    rt_list *out = rt_list_new();
    int64_t n = s.len, st;
    int w;
    if (maxsplit < 0) maxsplit = INT64_MAX;
    if (!rev) {
        int64_t i = 0;
        while (maxsplit-- > 0) {
            while (i < n && cp_space(cp_at(s, i, &w))) i += w;
            if (i == n) break;
            int64_t j = i;
            while (i < n && !cp_space(cp_at(s, i, &w))) i += w;
            rt_list_append(out, str_piece(s, j, i));
        }
        if (i < n) {
            while (i < n && cp_space(cp_at(s, i, &w))) i += w;
            if (i != n) rt_list_append(out, str_piece(s, i, n));
        }
    } else {
        int64_t i = n;
        while (maxsplit-- > 0) {
            while (i > 0 && cp_space(cp_before(s, i, &st))) i = st;
            if (i == 0) break;
            int64_t j = i;
            while (i > 0 && !cp_space(cp_before(s, i, &st))) i = st;
            rt_list_append(out, str_piece(s, i, j));
        }
        if (i > 0) {
            while (i > 0 && cp_space(cp_before(s, i, &st))) i = st;
            if (i != 0) rt_list_append(out, str_piece(s, 0, i));
        }
        list_reverse_items(out);
    }
    return rt_val_list(out);
}

static rt_val str_split_sep(rt_str s, rt_str sep, int64_t maxsplit, bool rev)
{
    if (sep.len == 0) rt_fail("ValueError", "empty separator");
    rt_list *out = rt_list_new();
    if (!rev) {
        int64_t pos = 0;
        while (maxsplit != 0) {
            int64_t p = bfind(s.p + pos, s.len - pos, sep.p, sep.len);
            if (p < 0) break;
            rt_list_append(out, str_piece(s, pos, pos + p));
            pos += p + sep.len;
            if (maxsplit > 0) maxsplit--;
        }
        rt_list_append(out, str_piece(s, pos, s.len));
    } else {
        int64_t end = s.len;
        while (maxsplit != 0) {
            int64_t p = brfind(s.p, end, sep.p, sep.len);
            if (p < 0) break;
            rt_list_append(out, str_piece(s, p + sep.len, end));
            end = p;
            if (maxsplit > 0) maxsplit--;
        }
        rt_list_append(out, str_piece(s, 0, end));
        list_reverse_items(out);
    }
    return rt_val_list(out);
}

static bool in_chars(rt_str chars, uint32_t c)
{
    int w;
    for (int64_t i = 0; i < chars.len; i += w) if (cp_at(chars, i, &w) == c) return true;
    return false;
}

static rt_val str_strip(rt_str s, rt_val *args, int64_t nargs, bool left, bool right, const char *who)
{
    bool ws = nargs == 0 || rt_val_is_none(args[0]);
    rt_str chars = { "", 0 };
    if (!ws) chars = arg_str(args[0], who);
    int64_t i = 0, j = s.len, st;
    int w;
    if (left) {
        while (i < j) {
            uint32_t c = cp_at(s, i, &w);
            if (!(ws ? cp_space(c) : in_chars(chars, c))) break;
            i += w;
        }
    }
    if (right) {
        while (j > i) {
            uint32_t c = cp_before(s, j, &st);
            if (!(ws ? cp_space(c) : in_chars(chars, c))) break;
            j = st;
        }
    }
    return str_piece(s, i, j);
}

static rt_val triple(rt_val a, rt_val b, rt_val c)
{
    rt_val it[3] = { a, b, c };
    return rt_val_tuple(rt_tuple_from(3, it));
}

static rt_val pair(rt_val a, rt_val b)
{
    rt_val it[2] = { a, b };
    return rt_val_tuple(rt_tuple_from(2, it));
}

static rt_val str_justify(rt_str s, rt_val *args, int64_t nargs, int kind, const char *who)   /* 0 ljust, 1 rjust, 2 center */
{
    int64_t width = arg_index(args[0]), n = str_ncp(s);
    rt_str fill = { " ", 1 };
    if (nargs > 1) {
        fill = arg_str(args[1], who);
        if (rt_str_len(fill) != 1) rt_fail("TypeError", "The fill character must be exactly one character long");
    }
    if (width <= n) return rt_val_str(s);
    int64_t marg = width - n, left = kind == 0 ? 0 : kind == 1 ? marg : marg / 2 + (marg & width & 1);
    if (marg > INT64_MAX / 8) rt_fail("MemoryError", "");
    size_t mark = g_sb.len;
    for (int64_t i = 0; i < left; i++) sb_put(fill.p, (size_t)fill.len);
    sb_put(s.p, (size_t)s.len);
    for (int64_t i = 0; i < marg - left; i++) sb_put(fill.p, (size_t)fill.len);
    return rt_val_str(sb_take(mark));
}

static rt_val str_zfill(rt_str s, int64_t width)
{
    int64_t n = str_ncp(s);
    if (width <= n) return rt_val_str(s);
    if (width - n > INT64_MAX / 8) rt_fail("MemoryError", "");
    size_t mark = g_sb.len;
    int64_t skip = s.len > 0 && (s.p[0] == '+' || s.p[0] == '-') ? 1 : 0;
    if (skip) sb_put(s.p, 1);
    for (int64_t i = 0; i < width - n; i++) sb_putc('0');
    sb_put(s.p + skip, (size_t)(s.len - skip));
    return rt_val_str(sb_take(mark));
}

static bool cp_linebreak(uint32_t c) { return (c >= 0x0a && c <= 0x0d) || (c >= 0x1c && c <= 0x1e) || c == 0x85 || c == 0x2028 || c == 0x2029; }

static rt_val str_splitlines(rt_str s, bool keepends)
{
    rt_list *out = rt_list_new();
    int64_t i = 0, start = 0;
    int w;
    while (i < s.len) {
        uint32_t c = cp_at(s, i, &w);
        if (!cp_linebreak(c)) { i += w; continue; }
        int64_t eol = i;
        i += w;
        if (c == '\r' && i < s.len && s.p[i] == '\n') i++;
        rt_list_append(out, str_piece(s, start, keepends ? i : eol));
        start = i;
    }
    if (start < s.len) rt_list_append(out, str_piece(s, start, s.len));
    return rt_val_list(out);
}

static rt_val str_expandtabs(rt_str s, int64_t tabsize)
{
    size_t mark = g_sb.len;
    int64_t col = 0;
    for (int64_t i = 0; i < s.len; ) {
        int w = u8_lead_len((unsigned char)s.p[i]);
        char c = s.p[i];
        if (c == '\t') {
            if (tabsize > 0) {
                int64_t pad = tabsize - col % tabsize;
                if (pad > INT64_MAX / 8 - col) rt_fail("MemoryError", "");
                for (int64_t k = 0; k < pad; k++) sb_putc(' ');
                col += pad;
            }
        } else {
            sb_put(s.p + i, (size_t)w);
            col++;
            if (c == '\n' || c == '\r') col = 0;
        }
        i += w;
    }
    return rt_val_str(sb_take(mark));
}

/* ---------- character classes and case methods: the tables of unicode_tables.h come from CPython (tools/gen_unicode_tables.py) ---------- */

static bool cp_alpha(uint32_t c) { return c < 0x80 ? ((c | 32u) - 'a') < 26u : rt_uni_is_alpha(c); }
static bool cp_decimal(uint32_t c) { return c < 0x80 ? (c - '0') < 10u : rt_uni_is_decimal(c); }
static bool cp_digit(uint32_t c) { return c < 0x80 ? (c - '0') < 10u : rt_uni_is_digit(c); }
static bool cp_numeric(uint32_t c) { return c < 0x80 ? (c - '0') < 10u : rt_uni_is_numeric(c); }
static bool cp_alnum(uint32_t c) { return cp_alpha(c) || cp_decimal(c) || cp_digit(c) || cp_numeric(c); }
static bool cp_lowercase(uint32_t c) { return c < 0x80 ? (c - 'a') < 26u : rt_uni_is_lower(c); }
static bool cp_uppercase(uint32_t c) { return c < 0x80 ? (c - 'A') < 26u : rt_uni_is_upper(c); }
static bool cp_titlecat(uint32_t c) { return c >= 0x80 && rt_uni_is_titlecat(c); }
static bool cp_ident_start(uint32_t c) { return c < 0x80 ? (((c | 32u) - 'a') < 26u || c == '_') : rt_uni_is_ident_start(c); }
static bool cp_ident_cont(uint32_t c) { return c < 0x80 ? (((c | 32u) - 'a') < 26u || c == '_' || (c - '0') < 10u) : rt_uni_is_ident_cont(c); }

/* every code point of s satisfies pred, and s is not empty (isalpha, isdigit, ...) */
static rt_val str_all(rt_str s, bool (*pred)(uint32_t))
{
    int w;
    if (s.len == 0) return rt_val_bool(false);
    for (int64_t i = 0; i < s.len; i += w) if (!pred(cp_at(s, i, &w))) return rt_val_bool(false);
    return rt_val_bool(true);
}

static rt_val str_isupper_islower(rt_str s, bool upper)           /* CPython: a titlecase or opposite-case letter is False; at least one cased letter */
{
    bool cased = false;
    int w;
    for (int64_t i = 0; i < s.len; i += w) {
        uint32_t c = cp_at(s, i, &w);
        if (upper ? cp_lowercase(c) : cp_uppercase(c)) return rt_val_bool(false);
        if (cp_titlecat(c)) return rt_val_bool(false);
        if (upper ? cp_uppercase(c) : cp_lowercase(c)) cased = true;
    }
    return rt_val_bool(cased);
}

static rt_val str_istitle(rt_str s)
{
    bool cased = false, prev = false;
    int w;
    for (int64_t i = 0; i < s.len; i += w) {
        uint32_t c = cp_at(s, i, &w);
        if (cp_uppercase(c) || cp_titlecat(c)) {
            if (prev) return rt_val_bool(false);
            prev = cased = true;
        } else if (cp_lowercase(c)) {
            if (!prev) return rt_val_bool(false);
            prev = cased = true;
        } else {
            prev = false;
        }
    }
    return rt_val_bool(cased);
}

static rt_val str_isidentifier(rt_str s)
{
    int w;
    if (s.len == 0) return rt_val_bool(false);
    if (!cp_ident_start(cp_at(s, 0, &w))) return rt_val_bool(false);
    for (int64_t i = w; i < s.len; i += w) if (!cp_ident_cont(cp_at(s, i, &w))) return rt_val_bool(false);
    return rt_val_bool(true);
}

static rt_val str_isprintable(rt_str s)
{
    int w;
    for (int64_t i = 0; i < s.len; i += w) if (!cp_printable(cp_at(s, i, &w))) return rt_val_bool(false);
    return rt_val_bool(true);
}

static void sb_mapped_fn(int (*fn)(uint32_t, uint32_t[3]), uint32_t c)
{
    uint32_t m[3];
    int mn = fn(c, m);
    if (mn) for (int k = 0; k < mn; k++) sb_cp(m[k]);
    else sb_cp(c);
}

static void sb_lower_at(rt_str s, int64_t i, int w, uint32_t c)               /* lower_ucs4: the code point at byte offset i, final sigma aware */
{
    if (c == 0x3A3) sb_cp(sigma_is_final(s, i, w) ? 0x3C2 : 0x3C3);
    else sb_mapped_fn(rt_uni_case_lower, c);
}

/* kind: 0 title, 1 capitalize, 2 swapcase, 3 casefold: CPython's do_title, do_capitalize, do_swapcase, do_casefold */
static rt_val str_case_method(rt_str s, int kind)
{
    size_t mark = g_sb.len;
    bool prev_cased = false;
    int w;
    for (int64_t i = 0; i < s.len; i += w) {
        uint32_t c = cp_at(s, i, &w);
        switch (kind) {
        case 0:
            if (prev_cased) sb_lower_at(s, i, w, c); else sb_mapped_fn(rt_uni_case_title, c);
            prev_cased = rt_uni_is_cased(c);
            break;
        case 1:
            if (i == 0) sb_mapped_fn(rt_uni_case_title, c); else sb_lower_at(s, i, w, c);
            break;
        case 2:
            if (cp_uppercase(c)) sb_lower_at(s, i, w, c);
            else if (cp_lowercase(c)) sb_mapped_fn(rt_uni_case_upper, c);
            else sb_cp(c);
            break;
        default:
            sb_mapped_fn(rt_uni_case_fold, c);
            break;
        }
    }
    return rt_val_str(sb_take(mark));
}

static bool str_tr_lookup(rt_val table, uint32_t cp, rt_val *out)
{
    if (rt_val_is_dict(table)) return rt_dict_lookup(rt_val_dict_ptr(table), rt_val_int((rt_int)cp), out);
    rt_try frame;
    rt_try_push(&frame);
    if (setjmp(frame.jb) == 0) {
        *out = rt_val_getitem(table, rt_val_int((rt_int)cp));
        rt_try_pop(&frame);
        return true;
    }
    rt_val exc = rt_try_caught(&frame);
    if (rt_exc_match(exc, &rt_exc_LookupError)) {
        rt_handler_exit(&frame);
        return false;
    }
    rt_raise_again(exc);
}

static void str_tr_append(char **buf, size_t *len, size_t *cap, const char *p, size_t n)
{
    if (*len + n > *cap) {
        size_t nc = *cap ? *cap * 2 : 64;
        while (nc < *len + n) nc *= 2;
        char *nb = (char *)rt_alloc_atomic(nc);
        if (*len) memcpy(nb, *buf, *len);
        *buf = nb;
        *cap = nc;
    }
    if (n) memcpy(*buf + *len, p, n);
    *len += n;
}

static void str_tr_cp(char **buf, size_t *len, size_t *cap, uint32_t c)
{
    char tmp[4];
    size_t n = 0;
    if (c < 0x80) { tmp[0] = (char)c; n = 1; }
    else if (c < 0x800) { tmp[0] = (char)(0xC0 | (c >> 6)); tmp[1] = (char)(0x80 | (c & 0x3F)); n = 2; }
    else if (c < 0x10000) { tmp[0] = (char)(0xE0 | (c >> 12)); tmp[1] = (char)(0x80 | ((c >> 6) & 0x3F)); tmp[2] = (char)(0x80 | (c & 0x3F)); n = 3; }
    else { tmp[0] = (char)(0xF0 | (c >> 18)); tmp[1] = (char)(0x80 | ((c >> 12) & 0x3F)); tmp[2] = (char)(0x80 | ((c >> 6) & 0x3F)); tmp[3] = (char)(0x80 | (c & 0x3F)); n = 4; }
    str_tr_append(buf, len, cap, tmp, n);
}

static rt_val str_translate(rt_str s, rt_val table)
{
    char *buf = NULL;
    size_t len = 0, cap = 0;
    int w;
    for (int64_t i = 0; i < s.len; i += w) {
        uint32_t c = cp_at(s, i, &w);
        rt_val mapped;
        if (!str_tr_lookup(table, c, &mapped)) {
            str_tr_append(&buf, &len, &cap, s.p + i, (size_t)w);
            continue;
        }
        if (rt_val_is_none(mapped)) continue;
        if (rt_val_is_obj(mapped) && rt_cls_ops) {
            if (!rt_cls_ops->pl_unwrap_tag(&mapped, RT_T_STR)) rt_cls_ops->pl_unwrap_tag(&mapped, RT_T_INT);
        }
        if (rt_val_is_str(mapped)) {
            str_tr_append(&buf, &len, &cap, rt_val_str_ptr(mapped)->p, (size_t)rt_val_str_ptr(mapped)->len);
        } else if (rt_val_is_int(mapped) || rt_val_is_bool(mapped)) {
            int64_t mv = rt_val_is_bool(mapped) ? (int64_t)rt_val_bval(mapped) : rt_val_i48(mapped);
            if (mv < 0 || mv > 0x10FFFF) rt_fail("ValueError", "character mapping must be in range(0x110000)");
            str_tr_cp(&buf, &len, &cap, (uint32_t)mv);
        } else if (rt_val_is_big(mapped)) {
            rt_fail("ValueError", "character mapping must be in range(0x110000)");
        } else {
            rt_fail("TypeError", "character mapping must return integer, None or str");
        }
    }
    return rt_val_str((rt_str){ buf ? buf : "", (int64_t)len });
}

rt_val rt_str_maketrans(rt_val *args, int64_t nargs)
{
    need_args("str", "maketrans", nargs, 1, 3);
    rt_dict *out = rt_dict_new();
    if (nargs == 1) {
        rt_val dval = args[0];
        if (rt_val_is_obj(dval) && rt_cls_ops) rt_cls_ops->pl_unwrap_tag(&dval, RT_T_DICT);
        if (!rt_val_is_dict(dval)) rt_fail("TypeError", "if you give only one argument to maketrans it must be a dict");
        rt_dict *d = rt_val_dict_ptr(dval);
        for (int64_t i = 0; i < d->nent; i++) {
            if (rt_val_is_dummy(d->ent[i].key)) continue;
            rt_val k = d->ent[i].key;
            rt_val v = d->ent[i].value;
            if (rt_val_is_obj(k) && rt_cls_ops) {
                if (!rt_cls_ops->pl_unwrap_tag(&k, RT_T_STR)) rt_cls_ops->pl_unwrap_tag(&k, RT_T_INT);
            }
            if (rt_val_is_str(k)) {
                rt_str ks = *rt_val_str_ptr(k);
                int w = 0;
                uint32_t cp = ks.len > 0 ? cp_at(ks, 0, &w) : 0;
                if (ks.len == 0 || w != ks.len) rt_fail("ValueError", "string keys in translatetable must be of length 1");
                rt_dict_set(out, rt_val_int((rt_int)cp), v);
            } else if (rt_val_is_int(k) || rt_val_is_bool(k) || rt_val_is_big(k)) {
                rt_dict_set(out, k, v);
            } else {
                rt_fail("TypeError", "keys in translate table mustbe strings or integers");
            }
        }
        return rt_val_dict(out);
    }
    rt_val a0 = args[0], a1 = args[1], a2 = nargs == 3 ? args[2] : rt_val_none();
    if (!rt_unwrap_str(&a0)) rt_fail("TypeError", "first maketrans argument must be a string if there is a second argument");
    if (!rt_unwrap_str(&a1)) rt_fail_fmt("TypeError", "maketrans() argument 2 must be str, not %s", arg_tname(a1));
    if (nargs == 3 && !rt_unwrap_str(&a2)) rt_fail_fmt("TypeError", "maketrans() argument 3 must be str, not %s", arg_tname(a2));
    rt_str s1 = *rt_val_str_ptr(a0);
    rt_str s2 = *rt_val_str_ptr(a1);
    int64_t i1 = 0, i2 = 0;
    while (i1 < s1.len && i2 < s2.len) {
        int w1, w2;
        uint32_t c1 = cp_at(s1, i1, &w1);
        uint32_t c2 = cp_at(s2, i2, &w2);
        rt_dict_set(out, rt_val_int((rt_int)c1), rt_val_int((rt_int)c2));
        i1 += w1;
        i2 += w2;
    }
    if (i1 < s1.len || i2 < s2.len) rt_fail("ValueError", "the first two maketrans arguments must have equal length");
    if (nargs == 3) {
        rt_str s3 = *rt_val_str_ptr(a2);
        int w3;
        for (int64_t i3 = 0; i3 < s3.len; i3 += w3) {
            uint32_t c3 = cp_at(s3, i3, &w3);
            rt_dict_set(out, rt_val_int((rt_int)c3), rt_val_none());
        }
    }
    return rt_val_dict(out);
}

static rt_val str_method_bm(rt_str s, uint16_t bid, const char *name, rt_val *args, int64_t nargs, bool *found)
{
    *found = true;
    switch (bid) {
    case RT_BM_encode: return rt_str_encode(s, args, nargs);
    case RT_BM_format: return rt_val_str(rt_str_fmt_method(s, args, nargs, NULL, NULL, 0));
    case RT_BM_maketrans: return rt_str_maketrans(args, nargs);
    case RT_BM_translate: need_args("str", name, nargs, 1, 1); return str_translate(s, args[0]);
    case RT_BM_count: need_args("str", name, nargs, 1, 3); return rt_val_int(str_count(s, arg_str_sub(args[0], name), args, nargs));
    case RT_BM_find: case RT_BM_rfind: case RT_BM_index: case RT_BM_rindex: {
        need_args("str", name, nargs, 1, 3);
        bool rev = bid == RT_BM_rfind || bid == RT_BM_rindex;
        int64_t p = str_search(s, arg_str_sub(args[0], name), args, nargs, rev);
        if (p < 0 && (bid == RT_BM_index || bid == RT_BM_rindex)) rt_fail("ValueError", "substring not found");
        return rt_val_int(p);
    }
    case RT_BM_startswith: case RT_BM_endswith:
        need_args("str", name, nargs, 1, 3); return rt_val_bool(str_affix(s, args, nargs, bid == RT_BM_endswith));
    case RT_BM_replace: {
        need_args("str", name, nargs, 2, 3);
        int64_t count = nargs > 2 ? arg_index(args[2]) : -1;
        return rt_val_str(str_replace(s, arg_str(args[0], "replace() argument 1 must be str, not %s"), arg_str(args[1], "replace() argument 2 must be str, not %s"), count));
    }
    case RT_BM_join: need_args("str", name, nargs, 1, 1); return rt_val_str(str_join(s, args[0]));
    case RT_BM_split: case RT_BM_rsplit: {
        need_args("str", name, nargs, 0, 2);
        int64_t maxsplit = nargs > 1 ? arg_index(args[1]) : -1;
        bool rev = bid == RT_BM_rsplit;
        if (nargs == 0 || rt_val_is_none(args[0])) return str_split_ws(s, maxsplit, rev);
        return str_split_sep(s, arg_str(args[0], "must be str or None, not %s"), maxsplit, rev);
    }
    case RT_BM_strip: need_args("str", name, nargs, 0, 1); return str_strip(s, args, nargs, true, true, "strip arg must be None or str");
    case RT_BM_lstrip: need_args("str", name, nargs, 0, 1); return str_strip(s, args, nargs, true, false, "lstrip arg must be None or str");
    case RT_BM_rstrip: need_args("str", name, nargs, 0, 1); return str_strip(s, args, nargs, false, true, "rstrip arg must be None or str");
    case RT_BM_partition: case RT_BM_rpartition: {
        need_args("str", name, nargs, 1, 1);
        rt_str sep = arg_str(args[0], "must be str, not %s");
        if (sep.len == 0) rt_fail("ValueError", "empty separator");
        bool rev = bid == RT_BM_rpartition;
        int64_t p = rev ? brfind(s.p, s.len, sep.p, sep.len) : bfind(s.p, s.len, sep.p, sep.len);
        rt_val e = rt_val_str((rt_str){ "", 0 });
        if (p < 0) return rev ? triple(e, e, rt_val_str(s)) : triple(rt_val_str(s), e, e);
        return triple(str_piece(s, 0, p), rt_val_str(sep), str_piece(s, p + sep.len, s.len));
    }
    case RT_BM_removeprefix: case RT_BM_removesuffix: {
        need_args("str", name, nargs, 1, 1);
        rt_val a0 = args[0];
        if (!rt_unwrap_str(&a0)) rt_fail_fmt("TypeError", "%s() argument must be str, not %s", name, tag_name(a0));
        rt_str x = *rt_val_str_ptr(a0);
        if (bid == RT_BM_removeprefix) { if (x.len > 0 && x.len <= s.len && memcmp(s.p, x.p, (size_t)x.len) == 0) return str_piece(s, x.len, s.len); }
        else if (x.len > 0 && x.len <= s.len && memcmp(s.p + s.len - x.len, x.p, (size_t)x.len) == 0) return str_piece(s, 0, s.len - x.len);
        return rt_val_str(s);
    }
    case RT_BM_zfill: need_args("str", name, nargs, 1, 1); return str_zfill(s, arg_index(args[0]));
    case RT_BM_ljust: need_args("str", name, nargs, 1, 2); return str_justify(s, args, nargs, 0, "The fill character must be a unicode character, not %s");
    case RT_BM_rjust: need_args("str", name, nargs, 1, 2); return str_justify(s, args, nargs, 1, "The fill character must be a unicode character, not %s");
    case RT_BM_center: need_args("str", name, nargs, 1, 2); return str_justify(s, args, nargs, 2, "The fill character must be a unicode character, not %s");
    case RT_BM_splitlines:
        need_args("str", name, nargs, 0, 1);
        return str_splitlines(s, nargs > 0 && rt_val_truthy(args[0]));
    case RT_BM_expandtabs: need_args("str", name, nargs, 0, 1); return str_expandtabs(s, nargs > 0 ? arg_index(args[0]) : 8);
    case RT_BM_isspace: {
        need_args("str", name, nargs, 0, 0);
        int w;
        for (int64_t i = 0; i < s.len; i += w) if (!cp_space(cp_at(s, i, &w))) return rt_val_bool(false);
        return rt_val_bool(s.len > 0);
    }
    case RT_BM_isalpha: need_args("str", name, nargs, 0, 0); return str_all(s, cp_alpha);
    case RT_BM_isdecimal: need_args("str", name, nargs, 0, 0); return str_all(s, cp_decimal);
    case RT_BM_isdigit: need_args("str", name, nargs, 0, 0); return str_all(s, cp_digit);
    case RT_BM_isnumeric: need_args("str", name, nargs, 0, 0); return str_all(s, cp_numeric);
    case RT_BM_isalnum: need_args("str", name, nargs, 0, 0); return str_all(s, cp_alnum);
    case RT_BM_isupper: case RT_BM_islower: need_args("str", name, nargs, 0, 0); return str_isupper_islower(s, bid == RT_BM_isupper);
    case RT_BM_istitle: need_args("str", name, nargs, 0, 0); return str_istitle(s);
    case RT_BM_isidentifier: need_args("str", name, nargs, 0, 0); return str_isidentifier(s);
    case RT_BM_isprintable: need_args("str", name, nargs, 0, 0); return str_isprintable(s);
    case RT_BM_title: case RT_BM_capitalize: case RT_BM_swapcase: case RT_BM_casefold:
        need_args("str", name, nargs, 0, 0);
        return str_case_method(s, bid == RT_BM_title ? 0 : bid == RT_BM_capitalize ? 1 : bid == RT_BM_swapcase ? 2 : 3);
    case RT_BM_isascii: {
        need_args("str", name, nargs, 0, 0);
        for (int64_t i = 0; i < s.len; i++) if ((unsigned char)s.p[i] >= 0x80) return rt_val_bool(false);
        return rt_val_bool(true);
    }
    default:
        *found = false;
        return none_val();
    }
}

/* ---------- list and tuple ---------- */

static void seq_range(int64_t len, rt_val *args, int64_t nargs, int64_t *st, int64_t *en)   /* index(x, start, stop) */
{
    int64_t a = 0, b = INT64_MAX;
    if (nargs > 1) {
        rt_val v = args[1], idx;
        if (rt_obj_try_index(v, &idx)) v = idx;
        if (rt_val_is_int(v) || rt_val_is_bool(v)) a = rt_val_i48(v);
        else if (rt_val_is_big(v)) a = rt_val_big_ptr(v)->neg ? -INT64_MAX : INT64_MAX;
        else rt_fail("TypeError", "slice indices must be integers or have an __index__ method");
    }
    if (nargs > 2) {
        rt_val v = args[2], idx;
        if (rt_obj_try_index(v, &idx)) v = idx;
        if (rt_val_is_int(v) || rt_val_is_bool(v)) b = rt_val_i48(v);
        else if (rt_val_is_big(v)) b = rt_val_big_ptr(v)->neg ? -INT64_MAX : INT64_MAX;
        else rt_fail("TypeError", "slice indices must be integers or have an __index__ method");
    }
    if (a < 0) { a += len; if (a < 0) a = 0; }
    if (b < 0) { b += len; if (b < 0) b = 0; }
    if (b > len) b = len;
    *st = a;
    *en = b;
}

/* sort: CPython's count_run + binary insertion for runs shorter than minrun; only `<` is used */
_Thread_local rt_val *sort_keys;                             /* while an index array is sorted by list.sort(key=): the keys it indexes */
_Thread_local rt_val *sort_keys_next;                        /* handed to the next sort_values call */
static bool sort_lt(rt_val a, rt_val b) { return sort_keys ? rt_val_lt(sort_keys[rt_val_i48(a)], sort_keys[rt_val_i48(b)]) : rt_val_lt(a, b); }

static void sort_binary(rt_val *a, int64_t n, int64_t sorted_upto)
{
    for (int64_t start = sorted_upto; start < n; start++) {
        int64_t l = 0, r = start;
        rt_val pivot = a[start];
        do {
            int64_t p = l + ((r - l) >> 1);
            if (sort_lt(pivot, a[p])) r = p; else l = p + 1;
        } while (l < r);
        for (int64_t p = start; p > l; p--) a[p] = a[p - 1];
        a[l] = pivot;
    }
}

static void sort_reverse_run(rt_val *a, int64_t n)
{
    for (int64_t i = 0, j = n - 1; i < j; i++, j--) { rt_val t = a[i]; a[i] = a[j]; a[j] = t; }
}

/* CPython 3.15 count_run: the length of the ascending-or-descending run at lo, made ascending (equal elements keep their order) */
static int64_t sort_count_run(rt_val *lo, int64_t nremaining)
{
    int64_t n, neq = 0;
    for (n = 1; n < nremaining; ++n) if (sort_lt(lo[n], lo[n - 1])) break;
    if (n == nremaining) return n;
    if (n > 1) {
        if (sort_lt(lo[0], lo[n - 1])) return n;
        sort_reverse_run(lo, n);
    }
    ++n;
    for (; n < nremaining; ++n) {
        if (sort_lt(lo[n], lo[n - 1])) {
            if (neq) { ++neq; sort_reverse_run(lo + n - neq, neq); neq = 0; }
        } else if (sort_lt(lo[n - 1], lo[n])) {
            break;
        } else {
            ++neq;
        }
    }
    if (neq) { ++neq; sort_reverse_run(lo + n - neq, neq); neq = 0; }
    sort_reverse_run(lo, n);
    for (; n < nremaining; ++n) if (sort_lt(lo[n], lo[n - 1])) break;
    return n;
}

/* runs as CPython finds them (count_run, then binary insertion up to minrun), merged pairwise: the same sorted result for every total
 * order; only lists of 64 or more elements holding NaN can order differently from CPython's galloping merges */
static void sort_values_run(rt_val *a, int64_t n)
{
    if (n < 2) return;
    int64_t minrun = n, r = 0;
    while (minrun >= 64) { r |= minrun & 1; minrun >>= 1; }
    minrun += r;
    int64_t nruns = 0, cap = n / minrun + 2;
    int64_t *bound = rt_alloc_atomic((size_t)(cap + 1) * sizeof(int64_t));
    bound[0] = 0;
    for (int64_t lo = 0; lo < n; ) {
        int64_t remaining = n - lo, run = sort_count_run(a + lo, remaining);
        if (run < minrun) {
            int64_t force = remaining < minrun ? remaining : minrun;
            sort_binary(a + lo, force, run);
            run = force;
        }
        lo += run;
        bound[++nruns] = lo;
    }
    if (nruns == 1) return;
    rt_val *tmp = rt_alloc((size_t)n * sizeof(rt_val));
    while (nruns > 1) {
        int64_t out = 0;
        for (int64_t k = 0; k < nruns; k += 2) {
            int64_t lo = bound[k], mid = bound[k + 1], hi = k + 2 <= nruns ? bound[k + 2] : mid, i = lo, j = mid, m = lo;
            while (i < mid && j < hi) tmp[m++] = sort_lt(a[j], a[i]) ? a[j++] : a[i++];
            while (i < mid) tmp[m++] = a[i++];
            while (j < hi) tmp[m++] = a[j++];
            bound[++out] = hi;
        }
        memcpy(a, tmp, (size_t)n * sizeof(rt_val));
        nruns = out;
    }
}

/* sort a[0..n): by the keys sort_keys_next points at (a is then an array of indices into them) or by the values themselves; a sort that
 * starts while another one compares (a user __lt__ that sorts) does not see the outer keys */
static void sort_values(rt_val *a, int64_t n)
{
    rt_val *saved = sort_keys;
    sort_keys = sort_keys_next;
    sort_keys_next = NULL;
    sort_values_run(a, n);
    sort_keys = saved;
}

static void sort_i64_reverse(rt_int *a, int64_t n)
{
    for (int64_t i = 0, j = n - 1; i < j; i++, j--) { rt_int t = a[i]; a[i] = a[j]; a[j] = t; }
}

static void sort_i64_binary(rt_int *a, int64_t n, int64_t sorted_upto)
{
    for (int64_t start = sorted_upto; start < n; start++) {
        int64_t l = 0, r = start;
        rt_int pivot = a[start];
        do {
            int64_t p = l + ((r - l) >> 1);
            if (pivot < a[p]) r = p; else l = p + 1;
        } while (l < r);
        for (int64_t p = start; p > l; p--) a[p] = a[p - 1];
        a[l] = pivot;
    }
}

static void sort_i64_run(rt_int *a, int64_t n)
{
    if (n < 2) return;
    int64_t minrun = n, r = 0;
    while (minrun >= 64) { r |= minrun & 1; minrun >>= 1; }
    minrun += r;
    int64_t nruns = 0, cap = n / minrun + 2;
    int64_t *bound = rt_alloc_atomic((size_t)(cap + 1) * sizeof(int64_t));
    bound[0] = 0;
    for (int64_t lo = 0; lo < n; ) {
        int64_t rem = n - lo, run = 1;
        if (rem > 1) {
            if (a[lo + 1] < a[lo]) {
                while (run < rem && a[lo + run] < a[lo + run - 1]) run++;
                sort_i64_reverse(a + lo, run);
            } else {
                while (run < rem && a[lo + run] >= a[lo + run - 1]) run++;
            }
        }
        if (run < minrun) {
            int64_t force = rem < minrun ? rem : minrun;
            sort_i64_binary(a + lo, force, run);
            run = force;
        }
        lo += run;
        bound[++nruns] = lo;
    }
    if (nruns == 1) return;
    rt_int *tmp = rt_alloc_atomic((size_t)n * sizeof(rt_int));
    while (nruns > 1) {
        int64_t out = 0;
        for (int64_t k = 0; k < nruns; k += 2) {
            int64_t lo = bound[k], mid = bound[k + 1], hi = k + 2 <= nruns ? bound[k + 2] : mid, i = lo, j = mid, m = lo;
            while (i < mid && j < hi) tmp[m++] = a[j] < a[i] ? a[j++] : a[i++];
            while (i < mid) tmp[m++] = a[i++];
            while (j < hi) tmp[m++] = a[j++];
            bound[++out] = hi;
        }
        memcpy(a, tmp, (size_t)n * sizeof(rt_int));
        nruns = out;
    }
}

static rt_val list_method_bm(rt_list *l, uint16_t bid, const char *name, rt_val *args, int64_t nargs, bool *found)
{
    *found = true;
    bool mt = rt_mt_is_active();
    switch (bid) {
    case RT_BM_append: need_args("list", name, nargs, 1, 1); rt_list_append(l, args[0]); return none_val();
    case RT_BM_clear:
        need_args("list", name, nargs, 0, 0);
        if (mt) rt_obj_lock(l);
        l->len = 0;
        if (mt) rt_obj_unlock(l);
        return none_val();
    case RT_BM_copy: need_args("list", name, nargs, 0, 0); return rt_val_list(rt_list_copy(l));
    case RT_BM_count: {
        need_args("list", name, nargs, 1, 1);
        int64_t c = 0;
        rt_list *src = mt ? rt_list_copy(l) : l;
        if (src->kind == RT_LIST_INT && (rt_val_is_int(args[0]) || rt_val_is_bool(args[0]))) {
            rt_int t = rt_val_i48(args[0]);
            for (int64_t i = 0; i < src->len; i++) if (src->u.i[i] == t) c++;
        } else {
            for (int64_t i = 0; i < src->len; i++) if (rt_val_eq(rt_list_item(src, i), args[0])) c++;
        }
        return rt_val_int(c);
    }
    case RT_BM_extend: need_args("list", name, nargs, 1, 1); rt_list_extend(l, args[0]); return none_val();
    case RT_BM_index: {
        need_args("list", name, nargs, 1, 3);
        int64_t st, en;
        rt_list *src = mt ? rt_list_copy(l) : l;
        seq_range(src->len, args, nargs, &st, &en);
        if (src->kind == RT_LIST_INT && (rt_val_is_int(args[0]) || rt_val_is_bool(args[0]))) {
            rt_int t = rt_val_i48(args[0]);
            for (int64_t i = st; i < en && i < src->len; i++) if (src->u.i[i] == t) return rt_val_int(i);
        } else {
            for (int64_t i = st; i < en && i < src->len; i++) if (rt_val_eq(rt_list_item(src, i), args[0])) return rt_val_int(i);
        }
        rt_fail("ValueError", "list.index(x): x not in list");
    }
    case RT_BM_insert: {
        need_args("list", name, nargs, 2, 2);
        int64_t i = arg_index(args[0]);
        if (mt) rt_obj_lock(l);
        if (i < 0) { i += l->len; if (i < 0) i = 0; }
        if (i > l->len) i = l->len;
        rt_list_append(l, args[1]);
        if (l->kind == RT_LIST_INT) {
            rt_int iv = l->u.i[l->len - 1];
            if (l->len - 1 > i) memmove(l->u.i + i + 1, l->u.i + i, (size_t)(l->len - 1 - i) * sizeof(rt_int));
            l->u.i[i] = iv;
        } else {
            if (l->len - 1 > i) memmove(l->u.v + i + 1, l->u.v + i, (size_t)(l->len - 1 - i) * sizeof(rt_val));
            l->u.v[i] = args[1];
            rt_gc_wb_buf_range(l->u.v, (size_t)l->cap * sizeof(rt_val), l->u.v + i, (size_t)(l->len - i) * sizeof(rt_val));
        }
        if (mt) rt_obj_unlock(l);
        return none_val();
    }
    case RT_BM_pop: {
        need_args("list", name, nargs, 0, 1);
        int64_t i = nargs > 0 ? arg_index(args[0]) : -1;
        if (mt) rt_obj_lock(l);
        if (l->len == 0) rt_fail("IndexError", "pop from empty list");
        if (i < 0) i += l->len;
        if (i < 0 || i >= l->len) rt_fail("IndexError", "pop index out of range");
        rt_val v;
        if (l->kind == RT_LIST_INT) {
            v = rt_val_int(l->u.i[i]);
            if (i + 1 < l->len) memmove(l->u.i + i, l->u.i + i + 1, (size_t)(l->len - i - 1) * sizeof(rt_int));
        } else {
            v = l->u.v[i];
            if (i + 1 < l->len) {
                size_t nb = (size_t)(l->len - i - 1) * sizeof(rt_val);
                memmove(l->u.v + i, l->u.v + i + 1, nb);
                rt_gc_wb_buf_range(l->u.v, (size_t)l->cap * sizeof(rt_val), l->u.v + i, nb);
            }
        }
        l->len--;
        if (mt) rt_obj_unlock(l);
        return v;
    }
    case RT_BM_remove: {
        need_args("list", name, nargs, 1, 1);
        if (mt) rt_obj_lock(l);
        if (l->kind == RT_LIST_INT && (rt_val_is_int(args[0]) || rt_val_is_bool(args[0]))) {
            rt_int t = rt_val_i48(args[0]);
            for (int64_t i = 0; i < l->len; i++) {
                if (l->u.i[i] != t) continue;
                if (i + 1 < l->len) memmove(l->u.i + i, l->u.i + i + 1, (size_t)(l->len - i - 1) * sizeof(rt_int));
                l->len--;
                if (mt) rt_obj_unlock(l);
                return none_val();
            }
            rt_fail("ValueError", "list.remove(x): x not in list");
        }
        for (int64_t i = 0; i < l->len; i++) {
            if (!rt_val_eq(rt_list_item(l, i), args[0])) continue;
            if (i + 1 < l->len) {
                if (l->kind == RT_LIST_INT) memmove(l->u.i + i, l->u.i + i + 1, (size_t)(l->len - i - 1) * sizeof(rt_int));
                else {
                    size_t nb = (size_t)(l->len - i - 1) * sizeof(rt_val);
                    memmove(l->u.v + i, l->u.v + i + 1, nb);
                    rt_gc_wb_buf_range(l->u.v, (size_t)l->cap * sizeof(rt_val), l->u.v + i, nb);
                }
            }
            l->len--;
            if (mt) rt_obj_unlock(l);
            return none_val();
        }
        rt_fail("ValueError", "list.remove(x): x not in list");
    }
    case RT_BM_reverse:
        need_args("list", name, nargs, 0, 0);
        if (mt) rt_obj_lock(l);
        list_reverse_items(l);
        if (mt) rt_obj_unlock(l);
        return none_val();
    case RT_BM_sort:
        if (nargs != 0) rt_fail("TypeError", "sort() takes no positional arguments");
        rt_list_sort_kw(l, rt_val_none(), rt_val_bool(false));
        return none_val();
    default:
        *found = false;
        return none_val();
    }
}

/* l.sort(key=key, reverse=reverse), the typed call: key None means no key function. Like CPython: the list looks empty while it is
 * sorted (also while the keys are computed), reverse=True reverses, sorts stably and reverses again, a list changed meanwhile is a
 * ValueError */
void rt_list_sort_kw(rt_list *l, rt_val key, rt_val reverse)
{
    bool rev = rt_val_truthy(reverse);
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(l);
    int64_t n = l->len, cap = l->cap;
    if (l->kind == RT_LIST_INT) {
        rt_int *items = l->u.i;
        l->u.i = NULL; l->len = 0; l->cap = 0; l->kind = RT_LIST_EMPTY;
        if (mt) rt_obj_unlock(l);
        if (rt_val_is_none(key)) {
            sort_i64_run(items, n);
            if (rev) sort_i64_reverse(items, n);
        } else if (n > 0) {
            rt_val *keys = rt_alloc((size_t)n * sizeof(rt_val));
            for (int64_t i = 0; i < n; i++) {
                rt_val x = rt_val_int(items[i]);
                keys[i] = rt_val_call(key, &x, 1);
            }
            if (rev) { sort_i64_reverse(items, n); sort_reverse_run(keys, n); }
            if (n > 1) {
                rt_val *idx = rt_alloc((size_t)n * sizeof(rt_val));
                rt_int *out = rt_alloc((size_t)n * sizeof(rt_int));
                for (int64_t i = 0; i < n; i++) idx[i] = rt_val_int(i);
                sort_keys_next = keys;
                sort_values(idx, n);
                for (int64_t i = 0; i < n; i++) out[i] = items[rt_val_i48(idx[i])];
                memcpy(items, out, (size_t)n * sizeof(rt_int));
            }
            if (rev) sort_i64_reverse(items, n);
        }
        if (mt) rt_obj_lock(l);
        if (l->kind != RT_LIST_EMPTY || l->u.v != NULL || l->len != 0 || l->cap != 0) rt_fail("ValueError", "list modified during sort");
        l->u.i = items; l->len = n; l->cap = cap; l->kind = RT_LIST_INT;
        rt_gc_wb_small(l);
        if (mt) rt_obj_unlock(l);
        return;
    }
    if (l->kind == RT_LIST_EMPTY) { if (mt) rt_obj_unlock(l); return; }
    rt_val *items = l->u.v;
    l->u.v = NULL; l->len = 0; l->cap = 0; l->kind = RT_LIST_EMPTY;
    if (mt) rt_obj_unlock(l);
    rt_val *keys = NULL;
    if (!rt_val_is_none(key) && n > 0) {
        keys = rt_alloc((size_t)n * sizeof(rt_val));
        for (int64_t i = 0; i < n; i++) {
            rt_val x = items[i];
            keys[i] = rt_val_call(key, &x, 1);
        }
    }
    if (rev) { sort_reverse_run(items, n); if (keys) sort_reverse_run(keys, n); }
    if (!keys) {
        sort_values(items, n);
    } else if (n > 1) {
        rt_val *idx = rt_alloc((size_t)n * sizeof(rt_val)), *out = rt_alloc((size_t)n * sizeof(rt_val));
        for (int64_t i = 0; i < n; i++) idx[i] = rt_val_int(i);
        sort_keys_next = keys;
        sort_values(idx, n);
        for (int64_t i = 0; i < n; i++) out[i] = items[rt_val_i48(idx[i])];
        memcpy(items, out, (size_t)n * sizeof(rt_val));
    }
    if (rev) sort_reverse_run(items, n);
    if (mt) rt_obj_lock(l);
    if (l->kind != RT_LIST_EMPTY || l->u.v != NULL || l->len != 0 || l->cap != 0) rt_fail("ValueError", "list modified during sort");
    l->u.v = items; l->len = n; l->cap = cap; l->kind = RT_LIST_VAL;
    rt_gc_wb_small(l);
    if (n > 0) rt_gc_wb_buf_range(items, (size_t)cap * sizeof(rt_val), items, (size_t)n * sizeof(rt_val));
    if (mt) rt_obj_unlock(l);
}

rt_val rt_val_sort_kw(rt_val recv, rt_val key, rt_val reverse)
{
    if (!rt_val_is_list(recv)) return rt_val_call_method_nm(recv, rt_wk(RT_WK_SORT), NULL, 0);
    rt_list_sort_kw(rt_val_list_ptr(recv), key, reverse);
    return rt_val_none();
}
/* d.update(m, **kw) with a dict receiver: the positional argument (a mapping or an iterable of pairs) first, then the keywords */
void rt_dict_update_kw(rt_val d, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw)
{
    if (nargs > 1) rt_fail_fmt("TypeError", "update expected at most 1 argument, got %lld", (long long)nargs);
    if (nargs == 1) rt_val_call_method_nm(d, rt_wk(RT_WK_UPDATE), args, 1);
    for (int64_t i = 0; i < nkw; i++) {
        rt_str k = { kn[i], (int64_t)strlen(kn[i]) };
        rt_dict_set(rt_val_dict_ptr(d), rt_val_str(k), kv[i]);
    }
}
static const char *const bm_kw_split[] = { "sep", "maxsplit", NULL };
static const char *const bm_kw_keepends[] = { "keepends", NULL };
static const char *const bm_kw_tabsize[] = { "tabsize", NULL };
static const char *const bm_kw_encdec[] = { "encoding", "errors", NULL };
/* The call of a builtin method with keywords: the names CPython accepts for list.sort, dict.update, str.format, str.split / rsplit,
 * splitlines and expandtabs (the tables of typed_methods.odin), turned into positions. false: not one of these methods. */
static bool bm_call_kw(rt_val recv, const char *name, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw, rt_val *out)
{
    const char *const *params = NULL;
    if (rt_val_is_list(recv) && IS("sort")) {
        rt_val key = rt_val_none(), rev = rt_val_bool(0);
        if (nargs > 0) rt_fail("TypeError", "sort() takes no positional arguments");
        for (int64_t i = 0; i < nkw; i++) {
            if (strcmp(kn[i], "key") == 0) key = kv[i];
            else if (strcmp(kn[i], "reverse") == 0) rev = kv[i];
            else rt_fail_fmt("TypeError", "sort() got an unexpected keyword argument '%s'", kn[i]);
        }
        *out = rt_val_sort_kw(recv, key, rev);
        return true;
    }
    if (rt_val_is_dict(recv) && IS("update")) {
        rt_dict_update_kw(recv, args, nargs, kn, kv, nkw);
        *out = rt_val_none();
        return true;
    }
    if (rt_val_is_str(recv)) {
        if (IS("format")) {
            *out = rt_val_str(rt_str_fmt_method(*rt_val_str_ptr(recv), args, nargs, kn, kv, nkw));
            return true;
        }
        if (IS("encode")) params = bm_kw_encdec;
        else if (IS("split") || IS("rsplit")) params = bm_kw_split;
        else if (IS("splitlines")) params = bm_kw_keepends;
        else if (IS("expandtabs")) params = bm_kw_tabsize;
    } else if (rt_val_is_bytes(recv) || rt_val_is_bytearray(recv)) {
        if (IS("decode")) params = bm_kw_encdec;
        else if (IS("split") || IS("rsplit")) params = bm_kw_split;
        else if (IS("splitlines")) params = bm_kw_keepends;
        else if (IS("expandtabs")) params = bm_kw_tabsize;
    } else {
        return false;
    }
    if (!params) return false;
    int64_t np = 0;
    while (params[np]) np++;
    rt_val *full = rt_alloc((size_t)(nargs + np + 1) * sizeof(rt_val));
    for (int64_t i = 0; i < nargs; i++) full[i] = args[i];
    int64_t used = nargs;
    for (int64_t i = 0; i < nkw; i++) {
        int64_t idx = -1;
        for (int64_t k = 0; k < np; k++) if (strcmp(params[k], kn[i]) == 0) idx = k;
        if (idx < 0) rt_fail_fmt("TypeError", "%s() got an unexpected keyword argument '%s'", name, kn[i]);
        if (idx < nargs) rt_fail_fmt("TypeError", "argument for %s() given by name ('%s') and position (%lld)", name, kn[i], (long long)(idx + 1));
        while (used <= idx) full[used++] = rt_val_none();
        full[idx] = kv[i];
    }
    *out = rt_val_call_method(recv, name, full, used);
    return true;
}
/* A call with keywords through the function value of a bound builtin method (`self.data.sort(*args, **kwds)`): true when handled. */
bool bm_bound_call_kw(rt_val recv, rt_val fn, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw, rt_val *out)
{
    if (!rt_val_is_func(fn) || (!rt_val_is_list(recv) && !rt_val_is_str(recv) && !rt_val_is_dict(recv) && !rt_val_is_bytes(recv) && !rt_val_is_bytearray(recv))) return false;
    const rt_func *f = rt_val_func_ptr(fn);
    if (!f->name || bm_find(f->name) != f) return false;
    return bm_call_kw(recv, f->name, args, nargs, kn, kv, nkw, out);
}

static rt_val tuple_method_bm(rt_tuple *t, uint16_t bid, const char *name, rt_val *args, int64_t nargs, bool *found)
{
    *found = true;
    switch (bid) {
    case RT_BM_count: {
        need_args("tuple", name, nargs, 1, 1);
        int64_t c = 0;
        for (int64_t i = 0; i < t->len; i++) if (rt_val_eq(t->items[i], args[0])) c++;
        return rt_val_int(c);
    }
    case RT_BM_index: {
        need_args("tuple", name, nargs, 1, 3);
        int64_t st, en;
        seq_range(t->len, args, nargs, &st, &en);
        for (int64_t i = st; i < en && i < t->len; i++) if (rt_val_eq(t->items[i], args[0])) return rt_val_int(i);
        rt_fail("ValueError", "tuple.index(x): x not in tuple");
    }
    default:
        *found = false;
        return none_val();
    }
}

/* ---------- range ---------- */

static rt_val range_method_bm(rt_val recv, uint16_t bid, const char *name, rt_val *args, int64_t nargs, bool *found)
{
    *found = true;
    bool count = bid == RT_BM_count;
    if (count || bid == RT_BM_index) {
        if (nargs != 1) rt_fail_fmt("TypeError", "range.%s() takes exactly one argument (%lld given)", name, (long long)nargs);
        if (count && rt_val_is_obj(args[0])) {                    /* its __eq__ may accept several items */
            rt_iter it = rt_val_iter(recv);
            rt_val e;
            int64_t c = 0;
            while (rt_iter_next(&it, &e)) if (rt_val_eq(e, args[0])) c++;
            return rt_val_int(c);
        }
        rt_pint pos;
        bool hit = range_search(rt_val_range_ptr(recv), args[0], &pos);
        if (count) return rt_val_int(hit ? 1 : 0);
        if (hit) return rt_pint_to_val(pos);
        bool exact = rt_val_is_int(args[0]) || rt_val_is_bool(args[0]) || rt_val_is_big(args[0]);      /* CPython looks an exact int or bool up by arithmetic, anything else by iteration */
        rt_fail("ValueError", exact ? "range.index(x): x not in range" : "sequence.index(x): x not in sequence");
    }
    *found = false;
    return none_val();
}

/* ---------- dict ---------- */

static bool dict_item_iter(rt_val item, rt_iter *out)
{
    rt_try tr;
    rt_try_push(&tr);
    if (RT_SETJMP(tr.jb) == 0) {
        *out = rt_val_iter(item);
        rt_try_pop(&tr);
        return true;
    }
    rt_val ex = rt_try_caught(&tr);
    if (rt_exc_match(ex, &rt_exc_TypeError)) return false;
    rt_raise_again(ex);
}

void dict_update_from(rt_dict *d, rt_val src)
{
    if (rt_val_is_dict(src)) {
        rt_dict *o = rt_val_dict_ptr(src);
        if (!rt_mt_is_active() && d->len == 0 && o->len > 0 && d != o) {
            if (d->proxy) rt_fail("TypeError", "'mappingproxy' object does not support item assignment");
            dict_copy_from_exact(d, o);
            return;
        }
        int64_t used = o->len;
        for (int64_t i = 0; i < o->nent; i++) {
            if (rt_val_is_dummy(o->ent[i].key)) continue;
            rt_dict_set(d, o->ent[i].key, o->ent[i].value);
            if (o->len != used) rt_fail("RuntimeError", "dictionary changed size during iteration");
        }
        return;
    }
    if (rt_val_is_obj(src) && rt_val_hasattr(src, rt_wk(RT_WK_KEYS))) {
        rt_val ks = rt_val_call_method_nm(src, rt_wk(RT_WK_KEYS), NULL, 0);
        rt_iter it = rt_val_iter(ks);
        rt_val k;
        while (rt_iter_next(&it, &k)) rt_dict_set(d, k, rt_val_getitem(src, k));
        return;
    }
    rt_iter it = rt_val_iter(src);
    rt_val item;
    int64_t n = 0;
    while (rt_iter_next(&it, &item)) {
        rt_val parts[3];
        int64_t cnt = 0;
        rt_iter sub;
        if (!dict_item_iter(item, &sub))
            rt_fail_fmt("TypeError", "object is not iterable\nCannot convert dictionary update sequence element #%lld to a sequence", (long long)n);
        rt_val x;
        while (rt_iter_next(&sub, &x)) { if (cnt < 3) parts[cnt] = x; cnt++; }
        if (cnt != 2) rt_fail_fmt("ValueError", "dictionary update sequence element #%lld has length %lld; 2 is required", (long long)n, (long long)cnt);
        rt_dict_set(d, parts[0], parts[1]);
        n++;
    }
}
rt_val rt_val_dict_ior(rt_val a, rt_val b)
{
    dict_update_from(rt_val_dict_ptr(a), b);
    return a;
}

static rt_val dict_method_bm(rt_dict *d, uint16_t bid, const char *name, rt_val *args, int64_t nargs, bool *found)
{
    *found = true;
    if (d->proxy && (bid == RT_BM_pop || bid == RT_BM_popitem || bid == RT_BM_setdefault || bid == RT_BM_update || bid == RT_BM_clear)) { *found = false; return none_val(); }   /* a mappingproxy has none of these */
    bool mt = rt_mt_is_active();
    switch (bid) {
    case RT_BM_get: {
        need_args("dict", name, nargs, 1, 2);
        rt_val v;
        if (rt_dict_lookup(d, args[0], &v)) return v;
        return nargs > 1 ? args[1] : none_val();
    }
    case RT_BM_pop: {
        need_args("dict", name, nargs, 1, 2);
        if (mt) rt_obj_lock(d);
        if (d->len == 0) {
            if (mt) rt_obj_unlock(d);
            if (nargs > 1) return args[1];
            rt_fail_key(args[0]);
        }
        rt_val v;
        if (rt_dict_lookup(d, args[0], &v)) { rt_dict_delete(d, args[0]); if (mt) rt_obj_unlock(d); return v; }
        if (mt) rt_obj_unlock(d);
        if (nargs > 1) return args[1];
        rt_fail_key(args[0]);
    }
    case RT_BM_popitem: {
        need_args("dict", name, nargs, 0, 0);
        if (mt) rt_obj_lock(d);
        if (d->len == 0) rt_fail_key(rt_val_str(RT_STR("popitem(): dictionary is empty")));
        int64_t i = d->nent - 1;
        while (rt_val_is_dummy(d->ent[i].key)) i--;
        rt_val k = d->ent[i].key, v = d->ent[i].value;
        rt_dict_delete(d, k);
        d->nent = i;                                                  /* the entry and the dead ones behind it are free again, as in CPython */
        if (mt) rt_obj_unlock(d);
        return pair(k, v);
    }
    case RT_BM_setdefault: {
        need_args("dict", name, nargs, 1, 2);
        if (mt) rt_obj_lock(d);
        rt_val v;
        if (rt_dict_lookup(d, args[0], &v)) { if (mt) rt_obj_unlock(d); return v; }
        v = nargs > 1 ? args[1] : none_val();
        rt_dict_set(d, args[0], v);
        if (mt) rt_obj_unlock(d);
        return v;
    }
    case RT_BM_update:
        if (nargs > 1) rt_fail_fmt("TypeError", "update expected at most 1 argument, got %lld", (long long)nargs);
        if (nargs == 1) dict_update_from(d, args[0]);
        return none_val();
    case RT_BM_clear:
        need_args("dict", name, nargs, 0, 0);
        if (mt) rt_obj_lock(d);
        d->ent = NULL;
        d->idx = NULL;
        d->cap = 0;
        d->mask = 0;
        d->nent = 0;
        d->len = 0;
        d->keykind = 0;
        if (mt) rt_obj_unlock(d);
        return none_val();
    case RT_BM_copy: {
        need_args("dict", name, nargs, 0, 0);
        if (mt) {
            rt_obj_lock(d);
            int64_t n = d->nent;
            rt_val *ks = n > 0 ? rt_alloc_kind((size_t)n * sizeof(rt_val), RT_GCK_VALS) : NULL;
            rt_val *vs = n > 0 ? rt_alloc_kind((size_t)n * sizeof(rt_val), RT_GCK_VALS) : NULL;
            int64_t m = 0;
            for (int64_t i = 0; i < n; i++) {
                if (!rt_val_is_dummy(d->ent[i].key)) { ks[m] = d->ent[i].key; vs[m] = d->ent[i].value; m++; }
            }
            rt_obj_unlock(d);
            rt_dict *c = rt_dict_new_cap(m);
            for (int64_t i = 0; i < m; i++) rt_dict_set(c, ks[i], vs[i]);
            return rt_val_dict(c);
        }
        rt_dict *c = rt_dict_new();
        dict_copy_from_exact(c, d);
        return rt_val_dict(c);
    }
    case RT_BM_fromkeys: {
        need_args("dict", name, nargs, 1, 2);
        rt_dict *c = rt_dict_new();
        rt_iter it = rt_val_iter(args[0]);
        rt_val k;
        while (rt_iter_next(&it, &k)) rt_dict_set(c, k, nargs > 1 ? args[1] : none_val());
        return rt_val_dict(c);
    }
    default:
        *found = false;
        return none_val();
    }
}

/* ---------- numbers ---------- */

static rt_val num_method_bm(rt_val v, uint16_t bid, const char *name, rt_val *args, int64_t nargs, bool *found)
{
    (void)args;
    *found = true;
    if (bid == RT_BM___index__ && !rt_val_is_float(v)) {                      /* int.__index__() and bool.__index__(): the int itself */
        need_args("int", name, nargs, 0, 0);
        return rt_val_is_bool(v) ? rt_val_int(rt_val_i48(v)) : v;
    }
    if (rt_val_is_big(v)) {                                          /* an int beyond 64 bits (rt_big.inc) */
        switch (bid) {
        case RT_BM_conjugate: need_args("number", name, nargs, 0, 0); return v;
        case RT_BM_is_integer: need_args("number", name, nargs, 0, 0); return rt_val_bool(true);
        case RT_BM_bit_length: need_args("int", name, nargs, 0, 0); return rt_val_int(rt_big_bit_length(v));
        case RT_BM_bit_count: need_args("int", name, nargs, 0, 0); return rt_val_int(rt_big_bit_count(v));
        case RT_BM_as_integer_ratio: need_args("number", name, nargs, 0, 0); return pair(v, rt_val_int(1));
        default: *found = false; return none_val();
        }
    }
    switch (bid) {
    case RT_BM_conjugate: need_args("number", name, nargs, 0, 0); return rt_val_is_float(v) ? v : rt_val_int(rt_val_i48(v));
    case RT_BM_is_integer:
        need_args("number", name, nargs, 0, 0);
        return rt_val_bool(!rt_val_is_float(v) || (isfinite(rt_val_flt(v)) && rt_val_flt(v) == floor(rt_val_flt(v))));
    case RT_BM_bit_length: case RT_BM_bit_count: {
        need_args("int", name, nargs, 0, 0);
        uint64_t u = rt_val_i48(v) < 0 ? (uint64_t)0 - (uint64_t)rt_val_i48(v) : (uint64_t)rt_val_i48(v);
        int64_t n = 0;
        if (bid == RT_BM_bit_length) { while (u) { n++; u >>= 1; } }
        else { while (u) { n += (int64_t)(u & 1); u >>= 1; } }
        return rt_val_int(n);
    }
    case RT_BM_as_integer_ratio: {
        need_args("number", name, nargs, 0, 0);
        if (!rt_val_is_float(v)) return pair(rt_val_int(rt_val_i48(v)), rt_val_int(1));
        double f = rt_val_flt(v);
        if (isinf(f)) rt_fail("OverflowError", "cannot convert Infinity to integer ratio");
        if (isnan(f)) rt_fail("ValueError", "cannot convert NaN to integer ratio");
        int e;
        double m = frexp(f, &e);
        for (int i = 0; i < 300 && m != floor(m); i++) { m *= 2.0; e--; }
        int64_t num = (int64_t)m, den = 1;
        if (e > 0) {
            if (e >= 63 || (num > 0 ? num : -num) >= ((int64_t)1 << (63 - e))) rt_overflow();
            num = (int64_t)((uint64_t)num << e);
        } else if (e < 0) {
            if (-e >= 63) rt_overflow();
            den = (int64_t)1 << -e;
        }
        return pair(rt_val_int(num), rt_val_int(den));
    }
    default:
        *found = false;
        return none_val();
    }
}

/* the call recv.name(args) of an implemented builtin method: true when handled (*out is the result) */
bool builtin_method_call_nm(rt_val recv, const rt_name *nm, rt_val *args, int64_t nargs, rt_val *out)
{
    if (!bm_tab_ready) bm_tab_init();
    uint16_t bid = nm->bm;
    if (bid == 0) return false;
    const char *name = nm->s.p;
    rt_val dv;
    if (bid <= RT_BM_DATA_LAST && builtin_data_attr_bm(recv, bid, &dv))
        rt_fail_fmt("TypeError", "'%s' object is not callable", tag_name(dv));
    if (bid > RT_BM_DATA_LAST && bid <= RT_BM_DUNDER_CALL_LAST) {
        switch (bid) {
        case RT_BM___contains__:
            if (rt_val_is_list(recv) || rt_val_is_tuple(recv) || rt_val_is_dict(recv) || rt_val_is_str(recv) || rt_val_is_set(recv) || rt_val_is_range(recv) || rt_val_is_bytes(recv) || rt_val_is_bytearray(recv)) {
                need_args(tag_name(recv), name, nargs, 1, 1);
                *out = rt_val_bool(rt_val_contains(recv, args[0]));
                return true;
            }
            break;
        case RT_BM___eq__:
            if (rt_val_is_str(recv)) {
                need_args("str", name, nargs, 1, 1);
                rt_val a0 = args[0];
                *out = rt_unwrap_str(&a0) ? rt_val_bool(rt_val_eq(recv, a0)) : rt_not_implemented();
                return true;
            }
            break;
        case RT_BM___len__:
            if (rt_val_is_list(recv) || rt_val_is_tuple(recv) || rt_val_is_dict(recv) || rt_val_is_str(recv) || rt_val_is_set(recv) || rt_val_is_range(recv) || rt_val_is_bytes(recv) || rt_val_is_bytearray(recv)) {
                need_args(tag_name(recv), name, nargs, 0, 0);
                *out = rt_val_int(rt_val_len(recv));
                return true;
            }
            break;
        case RT_BM___iter__:
            if (rt_val_is_list(recv) || rt_val_is_tuple(recv) || rt_val_is_dict(recv) || rt_val_is_str(recv) || rt_val_is_set(recv) || rt_val_is_range(recv) || rt_val_is_bytes(recv) || rt_val_is_bytearray(recv) || rt_val_is_view(recv)) {
                need_args(tag_name(recv), name, nargs, 0, 0);
                *out = rt_iter_builtin(recv, 0, rt_val_none());
                return true;
            }
            break;
        case RT_BM___getitem__:
            if (rt_val_is_list(recv) || rt_val_is_tuple(recv) || rt_val_is_dict(recv) || rt_val_is_str(recv) || rt_val_is_range(recv) || rt_val_is_bytes(recv) || rt_val_is_bytearray(recv)) {
                need_args(tag_name(recv), name, nargs, 1, 1);
                *out = rt_val_getitem(recv, args[0]);
                return true;
            }
            break;
        case RT_BM___setitem__:
            if (rt_val_is_list(recv) || rt_val_is_dict(recv) || rt_val_is_bytearray(recv)) {
                need_args(tag_name(recv), name, nargs, 2, 2);
                rt_val_setitem(recv, args[0], args[1]);
                *out = rt_val_none();
                return true;
            }
            break;
        case RT_BM___delitem__:
            if (rt_val_is_list(recv) || rt_val_is_dict(recv) || rt_val_is_bytearray(recv)) {
                need_args(tag_name(recv), name, nargs, 1, 1);
                rt_val_delitem(recv, args[0]);
                *out = rt_val_none();
                return true;
            }
            break;
        default: break;
        }
    }
    if (bid == RT_BM_to_bytes && (rt_val_is_int(recv) || rt_val_is_bool(recv) || rt_val_is_big(recv))) { *out = rt_int_to_bytes(recv, args, nargs); return true; }
    bool found = false;
    switch (rt_val_tag(recv)) {
    case RT_T_LIST: *out = list_method_bm(rt_val_list_ptr(recv), bid, name, args, nargs, &found); break;
    case RT_T_TUPLE: *out = tuple_method_bm(rt_val_tuple_ptr(recv), bid, name, args, nargs, &found); break;
    case RT_T_RANGE: *out = range_method_bm(recv, bid, name, args, nargs, &found); break;
    case RT_T_DICT: *out = dict_method_bm(rt_val_dict_ptr(recv), bid, name, args, nargs, &found); break;
    case RT_T_STR: *out = str_method_bm(*rt_val_str_ptr(recv), bid, name, args, nargs, &found); break;
    case RT_T_INT: case RT_T_BOOL: case RT_T_BIG: case RT_T_FLOAT: *out = num_method_bm(recv, bid, name, args, nargs, &found); break;
    default: break;
    }
    return found;
}

/* the call s.name(args) on a receiver whose static type is str: no boxing of the receiver; names that str_method does not handle
 * (upper, lower) go through the generic dispatch. The checker only lets the implemented names reach this entry. */
rt_val rt_str_call_method(rt_str s, const char *name, rt_val *args, int64_t nargs)
{
    return rt_str_call_method_nm(s, rt_name_c(name), args, nargs);
}

rt_val rt_str_call_method_nm(rt_str s, const rt_name *nm, rt_val *args, int64_t nargs)
{
    if (!bm_tab_ready) bm_tab_init();
    bool found = false;
    rt_val r = str_method_bm(s, nm->bm, nm->s.p, args, nargs, &found);
    if (found) return r;
    return rt_val_call_method_nm(rt_val_str(s), nm, args, nargs);
}
