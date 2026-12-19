/* Native core `_codecs` (C in CPython: Modules/_codecsmodule.c).
 * Bridges canopy's existing codec runtime (rt_str_encode / rt_bytes_decode_val / rt_codecs.c)
 * into the `_codecs` module interface that unmodified CPython Lib/codecs.py and Lib/encodings/ use. */

static rt_list *codecs_search_list;
static rt_dict *codecs_error_dict;

static void codecs_init_state(void)
{
    if (!codecs_search_list) {
        codecs_search_list = rt_list_new();
        rt_gc_add_root(&codecs_search_list, sizeof codecs_search_list);
    }
    if (!codecs_error_dict) {
        codecs_error_dict = rt_dict_new();
        rt_gc_add_root(&codecs_error_dict, sizeof codecs_error_dict);
    }
}

static rt_val codecs_normalize_encoding(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "_normalize_encoding() takes exactly one argument (%lld given)", (long long)n);
    if (!rt_val_is_str(a[0])) rt_fail_fmt("TypeError", "_normalize_encoding() argument must be str, not %s", tag_name(a[0]));
    rt_str s = *rt_val_str_ptr(a[0]);
    size_t mark = g_sb.len;
    int punct = 0;
    int started = 0;
    for (int64_t i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)s.p[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.') {
            if (punct && started) sb_putc('_');
            sb_putc((char)c);
            punct = 0;
            started = 1;
        } else {
            punct = 1;
        }
    }
    return rt_val_str(sb_take(mark));
}

static rt_val codecs_register(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "register() takes exactly one argument (%lld given)", (long long)n);
    codecs_init_state();
    rt_list_append(codecs_search_list, a[0]);
    return rt_val_none();
}

static rt_val codecs_unregister(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "unregister() takes exactly one argument (%lld given)", (long long)n);
    codecs_init_state();
    for (int64_t i = 0; i < codecs_search_list->len; i++) {
        if (rt_val_eq(rt_list_item(codecs_search_list, i), a[0])) {
            rt_list_delete(codecs_search_list, i);
            break;
        }
    }
    return rt_val_none();
}

static rt_func cf_encode;
static rt_func cf_decode;
static rt_val codecs_encode_one(const char *enc, rt_val *a, int64_t n);
static rt_val codecs_decode_one(const char *enc, rt_val *a, int64_t n);

static rt_val codecs_ci_encode(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_str(a[0])) rt_fail("TypeError", "CodecInfo.encode() missing codec name");
    return codecs_encode_one(rt_val_str_ptr(a[0])->p, a + 1, n - 1);
}

static rt_val codecs_ci_decode(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_str(a[0])) rt_fail("TypeError", "CodecInfo.decode() missing codec name");
    return codecs_decode_one(rt_val_str_ptr(a[0])->p, a + 1, n - 1);
}

static const char *const codecs_ci_pnames[] = { "self", "input", "errors" };
static rt_val codecs_ci_defaults[1] = { RT_VAL_NONE_INIT };
static rt_func cf_ci_encode = { .fn = codecs_ci_encode, .name = "encode", .nparams = 3, .ndefaults = 1, .defaults = codecs_ci_defaults, .pnames = codecs_ci_pnames };
static rt_func cf_ci_decode = { .fn = codecs_ci_decode, .name = "decode", .nparams = 3, .ndefaults = 1, .defaults = codecs_ci_defaults, .pnames = codecs_ci_pnames };

static rt_class *const codecs_info_bases[1] = { &rt_type_tuple };
static rt_class codecs_info_class;
static int codecs_info_inited;

static rt_val codecs_ci_repr(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &codecs_info_class))
        rt_fail("TypeError", "descriptor '__repr__' requires a 'CodecInfo' object");
    rt_val nm = rt_val_getattr_default(a[0], rt_name_c("name"), cstr_val("?"));
    const char *ns = (rt_val_is_str(nm)) ? rt_val_str_ptr(nm)->p : "?";
    char buf[160];
    int len = snprintf(buf, sizeof buf, "<codecs.CodecInfo object for encoding %s at %p>", ns, (void *)rt_val_obj_ptr(a[0]));
    return rt_val_str(make_str(buf, (size_t)len));
}

static rt_func cf_ci_repr = { .fn = codecs_ci_repr, .name = "CodecInfo.__repr__", .nparams = -1 };
static rt_slot codecs_info_slots[] = {
    RT_SLOT_FN("__repr__", cf_ci_repr),
};
static rt_class codecs_info_class = {
    .name = "CodecInfo",
    .slots = codecs_info_slots,
    .nslots = 1,
    .size = sizeof(rt_pobj),
    .bases = codecs_info_bases,
    .nbases = 1,
};

static rt_val codecs_lookup(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "lookup() takes exactly one argument (%lld given)", (long long)n);
    if (!rt_val_is_str(a[0])) rt_fail_fmt("TypeError", "lookup() argument must be str, not %s", tag_name(a[0]));
    codecs_init_state();
    rt_val norm = codecs_normalize_encoding(a, 1);
    rt_str ns = *rt_val_str_ptr(norm);
    size_t mark = g_sb.len;
    for (int64_t i = 0; i < ns.len; i++) {
        unsigned char c = (unsigned char)ns.p[i];
        sb_putc((c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : (char)c);
    }
    rt_val low = rt_val_str(sb_take(mark));
    for (int64_t i = 0; i < codecs_search_list->len; i++) {
        rt_val fn = rt_list_item(codecs_search_list, i);
        rt_val res = rt_val_call(fn, &low, 1);
        if (!rt_val_is_none(res)) return res;
    }
    int ckind = 0, carg = 0;
    const char *cname = NULL;
    char norm_buf[128];
    const char *norm_cstr = NULL;
    if ((size_t)rt_val_str_ptr(low)->len < sizeof norm_buf) {
        if (rt_val_str_ptr(low)->len > 0) memcpy(norm_buf, rt_val_str_ptr(low)->p, (size_t)rt_val_str_ptr(low)->len);
        norm_buf[rt_val_str_ptr(low)->len] = '\0';
        norm_cstr = norm_buf;
    }
    if (norm_cstr && rt_codec_lookup(norm_cstr, &ckind, &carg, &cname)) {
        rt_cls_enable();
        if (!codecs_info_inited) {
            codecs_info_inited = 1;
            rt_class_init(&codecs_info_class);
        }
        rt_val enc_name = cstr_val(cname);
        rt_val enc_fn = rt_bound_new(enc_name, rt_val_func(&cf_ci_encode));
        rt_val dec_fn = rt_bound_new(enc_name, rt_val_func(&cf_ci_decode));
        rt_val vals[4] = { enc_fn, dec_fn, rt_val_none(), rt_val_none() };
        rt_pobj *po = (rt_pobj *)rt_obj_new(&codecs_info_class, sizeof(rt_pobj));
        po->payload = rt_val_tuple(rt_tuple_from(4, vals));
        nm_set(&po->hdr, "name", enc_name);
        nm_set(&po->hdr, "encode", enc_fn);
        nm_set(&po->hdr, "decode", dec_fn);
        nm_set(&po->hdr, "streamreader", rt_val_none());
        nm_set(&po->hdr, "streamwriter", rt_val_none());
        nm_set(&po->hdr, "incrementalencoder", rt_val_none());
        nm_set(&po->hdr, "incrementaldecoder", rt_val_none());
        nm_set(&po->hdr, "_is_text_encoding", rt_val_bool(ckind != 9));
        return rt_val_obj(&po->hdr);
    }
    rt_fail_fmt("LookupError", "unknown encoding: %.*s", (int)rt_val_str_ptr(a[0])->len, rt_val_str_ptr(a[0])->p);
}

static rt_val codecs_err_strict(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "strict_errors() takes exactly one argument (%lld given)", (long long)n);
    rt_raise_val(a[0]);
}

static rt_val codecs_err_stub(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 1) rt_fail_fmt("TypeError", "error handler takes exactly one argument (%lld given)", (long long)n);
    rt_tuple *t = rt_tuple_new(2);
    t->items[0] = cstr_val("");
    t->items[1] = rt_val_int(0);
    return rt_val_tuple(t);
}

static rt_func cf_err_strict = { .fn = codecs_err_strict, .name = "strict_errors", .has_env = RT_FUNC_NOBIND, .nparams = -1 };
static rt_func cf_err_ignore = { .fn = codecs_err_stub, .name = "ignore_errors", .has_env = RT_FUNC_NOBIND, .nparams = -1 };
static rt_func cf_err_replace = { .fn = codecs_err_stub, .name = "replace_errors", .has_env = RT_FUNC_NOBIND, .nparams = -1 };
static rt_func cf_err_xml = { .fn = codecs_err_stub, .name = "xmlcharrefreplace_errors", .has_env = RT_FUNC_NOBIND, .nparams = -1 };
static rt_func cf_err_back = { .fn = codecs_err_stub, .name = "backslashreplace_errors", .has_env = RT_FUNC_NOBIND, .nparams = -1 };
static rt_func cf_err_name = { .fn = codecs_err_stub, .name = "namereplace_errors", .has_env = RT_FUNC_NOBIND, .nparams = -1 };
static rt_func cf_err_surr = { .fn = codecs_err_stub, .name = "surrogateescape_errors", .has_env = RT_FUNC_NOBIND, .nparams = -1 };
static rt_func cf_err_surrp = { .fn = codecs_err_stub, .name = "surrogatepass_errors", .has_env = RT_FUNC_NOBIND, .nparams = -1 };

static rt_val codecs_register_error(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "register_error() takes exactly 2 arguments (%lld given)", (long long)n);
    if (!rt_val_is_str(a[0])) rt_fail_fmt("TypeError", "register_error() argument 1 must be str, not %s", tag_name(a[0]));
    codecs_init_state();
    rt_dict_set(codecs_error_dict, a[0], a[1]);
    return rt_val_none();
}

static rt_val codecs_unregister_error(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "_unregister_error() takes exactly one argument (%lld given)", (long long)n);
    codecs_init_state();
    rt_val old;
    if (rt_dict_lookup(codecs_error_dict, a[0], &old)) {
        rt_dict_delete(codecs_error_dict, a[0]);
        return rt_val_bool(1);
    }
    return rt_val_bool(0);
}

static rt_val codecs_lookup_error(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "lookup_error() takes exactly one argument (%lld given)", (long long)n);
    if (!rt_val_is_str(a[0])) rt_fail_fmt("TypeError", "lookup_error() argument must be str, not %s", tag_name(a[0]));
    codecs_init_state();
    rt_val out;
    if (rt_dict_lookup(codecs_error_dict, a[0], &out)) return out;
    rt_fail_fmt("LookupError", "unknown error handler name '%s'", rt_val_str_ptr(a[0])->p);
}

static rt_val codecs_encode_one(const char *enc, rt_val *a, int64_t n)
{
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "%s_encode() takes 1 or 2 arguments (%lld given)", enc, (long long)n);
    if (!rt_val_is_str(a[0])) rt_fail_fmt("TypeError", "%s_encode() argument 1 must be str, not %s", enc, tag_name(a[0]));
    rt_val args[2];
    args[0] = cstr_val(enc);
    args[1] = n >= 2 && !rt_val_is_none(a[1]) ? a[1] : cstr_val("strict");
    rt_val res = rt_str_encode(*rt_val_str_ptr(a[0]), args, 2);
    rt_tuple *t = rt_tuple_new(2);
    t->items[0] = res;
    t->items[1] = rt_val_int(rt_val_len(a[0]));
    return rt_val_tuple(t);
}

static rt_val codecs_decode_one(const char *enc, rt_val *a, int64_t n)
{
    if (n < 1 || n > 3) rt_fail_fmt("TypeError", "%s_decode() takes from 1 to 3 arguments (%lld given)", enc, (long long)n);
    if (!RT_BYTESLIKE_P(a[0])) rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(a[0]));
    int is_final = (n >= 3) ? (rt_val_truthy(a[2]) ? 1 : 0) : 0;
    rt_val src = a[0];
    int64_t consumed = rt_val_len(src);
    if (!is_final && consumed > 0 && strcmp(enc, "utf-8") == 0) {
        const unsigned char *p = NULL;
        int64_t blen = 0;
        if (rt_val_is_bytes(src) || rt_val_is_bytearray(src)) {
            p = rt_val_bytes_ptr(src)->p;
            blen = rt_val_bytes_ptr(src)->len;
        }
        if (p && blen > 0) {
            /* Trim an incomplete trailing UTF-8 sequence when final=False. */
            int64_t check = blen < 4 ? blen : 4;
            for (int64_t back = 1; back <= check; back++) {
                unsigned char b = p[blen - back];
                if ((b & 0xC0u) == 0x80u) continue;
                int64_t need = (b >= 0xC2u && b <= 0xDFu) ? 2 : (b >= 0xE0u && b <= 0xEFu) ? 3 : (b >= 0xF0u && b <= 0xF4u) ? 4 : 1;
                if (back < need) {
                    consumed = blen - back;
                    src = rt_bytes_from(p, consumed);
                }
                break;
            }
        }
    }
    rt_val args[2];
    args[0] = cstr_val(enc);
    args[1] = n >= 2 && !rt_val_is_none(a[1]) ? a[1] : cstr_val("strict");
    rt_val res = rt_bytes_decode_val(src, args, 2);
    rt_tuple *t = rt_tuple_new(2);
    t->items[0] = res;
    t->items[1] = rt_val_int(consumed);
    return rt_val_tuple(t);
}

static rt_val codecs_encode(rt_val *a, int64_t n)
{
    if (n < 1 || n > 3) rt_fail_fmt("TypeError", "encode() takes from 1 to 3 arguments (%lld given)", (long long)n);
    rt_val args[2];
    args[0] = n >= 2 ? a[1] : cstr_val("utf-8");
    args[1] = n >= 3 ? a[2] : cstr_val("strict");
    if (rt_val_is_str(a[0])) return rt_str_encode(*rt_val_str_ptr(a[0]), args, 2);
    rt_fail_fmt("TypeError", "encode() argument 1 must be str, not %s", tag_name(a[0]));
}

static rt_val codecs_decode(rt_val *a, int64_t n)
{
    if (n < 1 || n > 3) rt_fail_fmt("TypeError", "decode() takes from 1 to 3 arguments (%lld given)", (long long)n);
    rt_val args[2];
    args[0] = n >= 2 ? a[1] : cstr_val("utf-8");
    args[1] = n >= 3 ? a[2] : cstr_val("strict");
    if (RT_BYTESLIKE_P(a[0])) return rt_bytes_decode_val(a[0], args, 2);
    rt_fail_fmt("TypeError", "decode() argument 1 must be bytes-like, not %s", tag_name(a[0]));
}

#define CODEC_PAIR(id, enc) \
    static rt_val cc_##id##_enc(rt_val *a, int64_t n) { return codecs_encode_one(enc, a, n); } \
    static rt_val cc_##id##_dec(rt_val *a, int64_t n) { return codecs_decode_one(enc, a, n); } \
    static rt_func cf_##id##_enc = { .fn = cc_##id##_enc, .name = #id "_encode", .has_env = RT_FUNC_NOBIND, .nparams = -1 }; \
    static rt_func cf_##id##_dec = { .fn = cc_##id##_dec, .name = #id "_decode", .has_env = RT_FUNC_NOBIND, .nparams = -1 };

CODEC_PAIR(utf_8, "utf-8")
CODEC_PAIR(utf_16, "utf-16")
CODEC_PAIR(utf_16_le, "utf-16-le")
CODEC_PAIR(utf_16_be, "utf-16-be")
CODEC_PAIR(utf_32, "utf-32")
CODEC_PAIR(utf_32_le, "utf-32-le")
CODEC_PAIR(utf_32_be, "utf-32-be")
CODEC_PAIR(ascii, "ascii")
CODEC_PAIR(latin_1, "latin-1")
CODEC_PAIR(unicode_escape, "unicode-escape")
CODEC_PAIR(raw_unicode_escape, "raw-unicode-escape")

static rt_val codecs_notimpl(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    rt_fail("NotImplementedError", "this _codecs helper is not implemented in canopy");
}

static rt_func cf_norm = { .fn = codecs_normalize_encoding, .name = "_normalize_encoding", .has_env = RT_FUNC_NOBIND, .nparams = -1 };
static rt_func cf_reg = { .fn = codecs_register, .name = "register", .has_env = RT_FUNC_NOBIND, .nparams = -1 };
static rt_func cf_unreg = { .fn = codecs_unregister, .name = "unregister", .has_env = RT_FUNC_NOBIND, .nparams = -1 };
static rt_func cf_lookup = { .fn = codecs_lookup, .name = "lookup", .has_env = RT_FUNC_NOBIND, .nparams = -1 };
static rt_func cf_reg_err = { .fn = codecs_register_error, .name = "register_error", .has_env = RT_FUNC_NOBIND, .nparams = -1 };
static rt_func cf_unreg_err = { .fn = codecs_unregister_error, .name = "_unregister_error", .has_env = RT_FUNC_NOBIND, .nparams = -1 };
static rt_func cf_lookup_err = { .fn = codecs_lookup_error, .name = "lookup_error", .has_env = RT_FUNC_NOBIND, .nparams = -1 };
static const char *const codecs_encdec_pnames[] = { "obj", "encoding", "errors" };
static rt_val codecs_encdec_defaults[2] = { RT_VAL_NONE_INIT, RT_VAL_NONE_INIT };
static rt_func cf_encode = { .fn = codecs_encode, .name = "encode", .has_env = RT_FUNC_NOBIND, .nparams = 3, .ndefaults = 2, .defaults = codecs_encdec_defaults, .pnames = codecs_encdec_pnames };
static rt_func cf_decode = { .fn = codecs_decode, .name = "decode", .has_env = RT_FUNC_NOBIND, .nparams = 3, .ndefaults = 2, .defaults = codecs_encdec_defaults, .pnames = codecs_encdec_pnames };
static rt_func cf_notimpl = { .fn = codecs_notimpl, .name = "_codecs_helper", .has_env = RT_FUNC_NOBIND, .nparams = -1 };

static void nm_build__codecs(rt_obj *m)
{
    codecs_init_state();
    rt_dict_set(codecs_error_dict, cstr_val("strict"), rt_val_func(&cf_err_strict));
    rt_dict_set(codecs_error_dict, cstr_val("ignore"), rt_val_func(&cf_err_ignore));
    rt_dict_set(codecs_error_dict, cstr_val("replace"), rt_val_func(&cf_err_replace));
    rt_dict_set(codecs_error_dict, cstr_val("xmlcharrefreplace"), rt_val_func(&cf_err_xml));
    rt_dict_set(codecs_error_dict, cstr_val("backslashreplace"), rt_val_func(&cf_err_back));
    rt_dict_set(codecs_error_dict, cstr_val("namereplace"), rt_val_func(&cf_err_name));
    rt_dict_set(codecs_error_dict, cstr_val("surrogateescape"), rt_val_func(&cf_err_surr));
    rt_dict_set(codecs_error_dict, cstr_val("surrogatepass"), rt_val_func(&cf_err_surrp));

    nm_set(m, "_normalize_encoding", rt_val_func(&cf_norm));
    nm_set(m, "register", rt_val_func(&cf_reg));
    nm_set(m, "unregister", rt_val_func(&cf_unreg));
    nm_set(m, "lookup", rt_val_func(&cf_lookup));
    nm_set(m, "register_error", rt_val_func(&cf_reg_err));
    nm_set(m, "_unregister_error", rt_val_func(&cf_unreg_err));
    nm_set(m, "lookup_error", rt_val_func(&cf_lookup_err));
    nm_set(m, "encode", rt_val_func(&cf_encode));
    nm_set(m, "decode", rt_val_func(&cf_decode));

#define CODEC_EXPORT(id) \
    nm_set(m, #id "_encode", rt_val_func(&cf_##id##_enc)); \
    nm_set(m, #id "_decode", rt_val_func(&cf_##id##_dec));

    CODEC_EXPORT(utf_8)
    CODEC_EXPORT(utf_16)
    CODEC_EXPORT(utf_16_le)
    CODEC_EXPORT(utf_16_be)
    CODEC_EXPORT(utf_32)
    CODEC_EXPORT(utf_32_le)
    CODEC_EXPORT(utf_32_be)
    CODEC_EXPORT(ascii)
    CODEC_EXPORT(latin_1)
    CODEC_EXPORT(unicode_escape)
    CODEC_EXPORT(raw_unicode_escape)
#undef CODEC_EXPORT
#undef CODEC_PAIR

    nm_set(m, "charmap_build", rt_val_func(&cf_notimpl));
    nm_set(m, "charmap_decode", rt_val_func(&cf_notimpl));
    nm_set(m, "charmap_encode", rt_val_func(&cf_notimpl));
    nm_set(m, "escape_decode", rt_val_func(&cf_notimpl));
    nm_set(m, "escape_encode", rt_val_func(&cf_notimpl));
    nm_set(m, "readbuffer_encode", rt_val_func(&cf_notimpl));
    nm_set(m, "utf_16_ex_decode", rt_val_func(&cf_notimpl));
    nm_set(m, "utf_32_ex_decode", rt_val_func(&cf_notimpl));
    nm_set(m, "utf_7_decode", rt_val_func(&cf_notimpl));
    nm_set(m, "utf_7_encode", rt_val_func(&cf_notimpl));
}

void rt_reg_mod__codecs(void) { rt_native_register("_codecs", nm_build__codecs); }
