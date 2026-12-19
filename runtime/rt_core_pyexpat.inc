/* canopy runtime: native core `pyexpat` (CPython 3.15.3 Modules/pyexpat.c).
 * Included by rt_core_pyexpat.c (and rt.c when CANOPY_WITH_PYEXPAT is defined).
 * Compiled and linked on demand ONLY when the program imports pyexpat / xml.parsers.expat.
 * Plain ISO C11 + libexpat: zero compiler extensions, warning-free under
 * -std=c11 -pedantic-errors -Wall -Wextra -Werror -O2. */

#include <limits.h>
#include <math.h>

#define PX_EXPAT_VER ((XML_MAJOR_VERSION * 10000) + (XML_MINOR_VERSION * 100) + XML_MICRO_VERSION)
#define PX_DEFAULT_BUFFER_SIZE 8192
#define PX_PARSEFILE_CHUNK 2048

/* ---------- handler indices (exact CPython 3.15.3 Modules/pyexpat.c set) ---------- */

enum {
    PX_H_START_ELEMENT = 0,
    PX_H_END_ELEMENT,
    PX_H_PROCESSING_INSTRUCTION,
    PX_H_CHARACTER_DATA,
    PX_H_UNPARSED_ENTITY_DECL,
    PX_H_NOTATION_DECL,
    PX_H_START_NAMESPACE_DECL,
    PX_H_END_NAMESPACE_DECL,
    PX_H_COMMENT,
    PX_H_START_CDATA_SECTION,
    PX_H_END_CDATA_SECTION,
    PX_H_DEFAULT,
    PX_H_DEFAULT_EXPAND,
    PX_H_NOT_STANDALONE,
    PX_H_EXTERNAL_ENTITY_REF,
    PX_H_START_DOCTYPE_DECL,
    PX_H_END_DOCTYPE_DECL,
    PX_H_ENTITY_DECL,
    PX_H_XML_DECL,
    PX_H_ELEMENT_DECL,
    PX_H_ATTLIST_DECL,
    PX_H_SKIPPED_ENTITY,
    PX_NUM_HANDLERS
};

/* ---------- parser object & exception class ---------- */

typedef struct {
    rt_obj hdr;
    /* All rt_val fields & GC-allocated buffer pointer live inside this rt_obj subclass.
     * px_parser_class does NOT set RT_CLS_GC_EXACT and sizeof > sizeof(rt_obj), so rt_obj_new
     * allocates via rt_alloc() (conservative scan): every handler, intern dict, saved_exc,
     * and character buffer is automatically traced by the GC. */
    rt_val handlers[PX_NUM_HANDLERS];
    rt_val intern;
    rt_val saved_exc;
    XML_Parser itself;
    char *buffer;
    int64_t buffer_size;
    int64_t buffer_used;
    int has_exc;
    int in_callback;
    int ordered_attributes;
    int specified_attributes;
    int namespace_prefixes;
    int reparse_deferral;
} px_parser_obj;

static rt_class *px_exc_bases[1] = { &rt_exc_Exception };
static rt_class px_error_class = {
    .name = "ExpatError",
    .size = sizeof(struct rt_exc),
    .bases = px_exc_bases,
    .nbases = 1,
    .is_exc = 1,
};

static rt_class px_parser_class;
static int px_classes_ready = 0;

static void px_init_classes(void);
static void px_sync_handler(px_parser_obj *self, int idx);

/* ---------- helpers ---------- */

static _Noreturn void px_raise_msg(const char *msg)
{
    px_init_classes();
    rt_val arg = sys_cstr(msg);
    rt_raise_val(exc_new_instance(&px_error_class, &arg, 1));
}

#if defined(XML_MAJOR_VERSION) && (XML_MAJOR_VERSION > 2 || (XML_MAJOR_VERSION == 2 && XML_MINOR_VERSION >= 9))
static inline int64_t px_get_line(XML_Parser p) { return (int64_t)XML_GetCurrentLineNumber64(p); }
static inline int64_t px_get_col(XML_Parser p) { return (int64_t)XML_GetCurrentColumnNumber64(p); }
static inline int64_t px_get_byte_idx(XML_Parser p) { return (int64_t)XML_GetCurrentByteIndex64(p); }
static inline const char *px_get_input_ctx(XML_Parser p, int64_t *off, int64_t *sz)
{
    int64_t o = 0;
    uint64_t s = 0;
    const char *r = XML_GetInputContext64(p, &o, &s);
    *off = o;
    *sz = (int64_t)s;
    return r;
}
#else
static inline int64_t px_get_line(XML_Parser p) { return (int64_t)XML_GetCurrentLineNumber(p); }
static inline int64_t px_get_col(XML_Parser p) { return (int64_t)XML_GetCurrentColumnNumber(p); }
static inline int64_t px_get_byte_idx(XML_Parser p) { return (int64_t)XML_GetCurrentByteIndex(p); }
static inline const char *px_get_input_ctx(XML_Parser p, int64_t *off, int64_t *sz)
{
    int o = 0, s = 0;
    const char *r = XML_GetInputContext(p, &o, &s);
    *off = (int64_t)o;
    *sz = (int64_t)s;
    return r;
}
#endif

static _Noreturn void px_seterror(px_parser_obj *self, enum XML_Error code)
{
    px_init_classes();
    int64_t lineno = self->itself ? px_get_line(self->itself) : 0;
    int64_t colno = self->itself ? px_get_col(self->itself) : 0;
    const char *estr = XML_ErrorString(code);
    if (!estr) estr = "unknown error";
    char buf[320];
    int n = snprintf(buf, sizeof buf, "%.200s: line %lld, column %lld",
                     estr, (long long)lineno, (long long)colno);
    if (n < 0) buf[0] = '\0';
    rt_val msg = sys_cstr(buf);
    rt_val err = exc_new_instance(&px_error_class, &msg, 1);
    rt_obj *eo = rt_val_obj_ptr(err);
    rt_obj_extra_put(eo, rt_name_c("code"), rt_val_int((rt_int)code));
    rt_obj_extra_put(eo, rt_name_c("lineno"), rt_val_int((rt_int)lineno));
    rt_obj_extra_put(eo, rt_name_c("offset"), rt_val_int((rt_int)colno));
    rt_raise_val(err);
}

static px_parser_obj *px_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &px_parser_class)) {
        rt_fail_fmt("TypeError", "descriptor '%s' for 'pyexpat.xmlparser' objects doesn't apply to a '%s' object",
                    meth, n < 1 ? "NoneType" : tag_name(a[0]));
    }
    return (px_parser_obj *)rt_val_obj_ptr(a[0]);
}

static int64_t px_int_arg(rt_val v)
{
    rt_int iv;
    if (rt_big_to_i64(v, &iv)) return iv;
    if (rt_val_is_big(v)) rt_fail("OverflowError", "Python int too large to convert to C long");
    if (rt_val_is_obj(v)) {
        rt_val idx;
        if (rt_obj_special(v, "__index__", NULL, 0, &idx)) {
            if (rt_big_to_i64(idx, &iv)) return iv;
            if (rt_val_is_big(idx)) rt_fail("OverflowError", "Python int too large to convert to C long");
        }
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

static unsigned long long px_ull_arg(rt_val v)
{
    rt_int iv;
    if (rt_val_is_int(v) || rt_val_is_bool(v)) {
        iv = rt_val_i48(v);
        if (iv < 0) rt_fail("ValueError", "Cannot convert negative int");
        return (unsigned long long)iv;
    }
    if (rt_val_is_big(v)) {
        if (rt_val_lt(v, rt_val_int(0))) rt_fail("ValueError", "Cannot convert negative int");
        if (rt_big_to_i64(v, &iv)) return (unsigned long long)iv;
        rt_val hi_v = rt_val_shr(v, rt_val_int(32));
        rt_val lo_v = rt_val_and(v, rt_val_int(0xFFFFFFFFLL));
        rt_int hi = 0, lo = 0;
        if (!rt_big_to_i64(hi_v, &hi) || hi < 0 || (uint64_t)hi > 0xFFFFFFFFULL || !rt_big_to_i64(lo_v, &lo)) {
            rt_fail("OverflowError", "Python int too large to convert to unsigned long long");
        }
        return (((unsigned long long)(uint32_t)hi) << 32) | (unsigned long long)(uint32_t)lo;
    }
    if (rt_val_is_obj(v)) {
        rt_val idx;
        if (rt_obj_special(v, "__index__", NULL, 0, &idx)) {
            return px_ull_arg(idx);
        }
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

static double px_float_arg(rt_val v)
{
    if (rt_val_is_float(v)) return rt_val_flt(v);
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return (double)rt_val_i48(v);
    if (rt_val_is_big(v)) return rt_val_flt(rt_val_to_float(v));
    if (rt_val_is_obj(v)) {
        rt_val fv;
        if (rt_obj_special(v, "__float__", NULL, 0, &fv) && rt_val_is_float(fv)) return rt_val_flt(fv);
        if (rt_obj_special(v, "__index__", NULL, 0, &fv)) return px_float_arg(fv);
    }
    rt_fail_fmt("TypeError", "must be real number, not %s", tag_name(v));
}

static const char *px_str_cstr_no_nul(rt_val v, const char *argname)
{
    if (!rt_val_is_str(v)) {
        rt_fail_fmt("TypeError", "%s must be str, not %s", argname, tag_name(v));
    }
    const rt_str *s = rt_val_str_ptr(v);
    if (s->len > 0 && memchr(s->p, '\0', (size_t)s->len) != NULL) {
        rt_fail("ValueError", "embedded null character");
    }
    char *buf = (char *)rt_alloc_atomic((size_t)s->len + 1);
    if (s->len > 0) memcpy(buf, s->p, (size_t)s->len);
    buf[s->len] = '\0';
    return buf;
}

static rt_val px_opt_str(const char *s)
{
    return s ? sys_cstr(s) : rt_val_none();
}

static rt_val px_str_len(const char *s, int len)
{
    if (!s || len <= 0) return sys_cstr("");
    return rt_val_str(make_str(s, (size_t)len));
}

static rt_val px_intern(px_parser_obj *self, const char *s)
{
    rt_val v = sys_cstr(s);
    if (rt_val_is_dict(self->intern)) {
        rt_dict *d = rt_val_dict_ptr(self->intern);
        rt_val existing;
        if (rt_dict_lookup(d, v, &existing)) return existing;
        rt_dict_set(d, v, v);
    }
    return v;
}

static rt_val px_opt_intern(px_parser_obj *self, const char *s)
{
    return s ? px_intern(self, s) : rt_val_none();
}

/* Flush buffered character data. Caller must be inside rt_try if invoked from a libexpat callback,
 * or outside libexpat so any raised exception propagates directly to Python. */
static void px_flush_buffer(px_parser_obj *self)
{
    if (!self->buffer || self->buffer_used <= 0) return;
    int64_t len = self->buffer_used;
    rt_val data = rt_val_str(make_str(self->buffer, (size_t)len));
    self->buffer_used = 0;
    rt_val fn = self->handlers[PX_H_CHARACTER_DATA];
    if (!rt_val_is_none(fn)) {
        rt_val_call(fn, &data, 1);
    }
}

/* Helper to re-raise a saved callback exception after XML_Parse returns. */
static void px_check_saved_exc(px_parser_obj *self)
{
    if (self->has_exc) {
        rt_val exc = self->saved_exc;
        self->has_exc = 0;
        self->saved_exc = rt_val_none();
        rt_raise_val(exc);
    }
}

/* ---------- UnknownEncodingHandler (single-byte encodings via Canopy codecs) ---------- */

static int px_decode_u8_one(const char *p, int64_t len, uint32_t *cp_out)
{
    if (len <= 0) return 0;
    unsigned char b0 = (unsigned char)p[0];
    if (b0 < 0x80u) {
        if (len != 1) return 0;
        *cp_out = b0;
        return 1;
    }
    if ((b0 & 0xE0u) == 0xC0u) {
        if (len != 2) return 0;
        *cp_out = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)((unsigned char)p[1] & 0x3Fu);
        return 1;
    }
    if ((b0 & 0xF0u) == 0xE0u) {
        if (len != 3) return 0;
        *cp_out = ((uint32_t)(b0 & 0x0Fu) << 12)
                | ((uint32_t)((unsigned char)p[1] & 0x3Fu) << 6)
                | (uint32_t)((unsigned char)p[2] & 0x3Fu);
        return 1;
    }
    if ((b0 & 0xF8u) == 0xF0u) {
        if (len != 4) return 0;
        *cp_out = ((uint32_t)(b0 & 0x07u) << 18)
                | ((uint32_t)((unsigned char)p[1] & 0x3Fu) << 12)
                | ((uint32_t)((unsigned char)p[2] & 0x3Fu) << 6)
                | (uint32_t)((unsigned char)p[3] & 0x3Fu);
        return 1;
    }
    return 0;
}

static int XMLCALL px_cb_unknown_encoding(void *data, const XML_Char *name, XML_Encoding *info)
{
    (void)data;
    if (!name || !info) return XML_STATUS_ERROR;
    volatile int status = XML_STATUS_ERROR;
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        unsigned char all[256];
        for (int i = 0; i < 256; i++) all[i] = (unsigned char)i;
        rt_val enc_v = sys_cstr(name);
        rt_val dargs[2] = { enc_v, sys_cstr("replace") };
        rt_val sargs[2] = { enc_v, sys_cstr("strict") };
        rt_val all_b = rt_bytes_from(all, 256);
        rt_val decoded = rt_bytes_decode_val(all_b, dargs, 2);
        if (rt_val_is_str(decoded)) {
            const rt_str *ds = rt_val_str_ptr(decoded);
            volatile int64_t pos = 0;
            volatile int count = 0;
            int map[256];
            while (pos < ds->len && count < 256) {
                unsigned char b0 = (unsigned char)ds->p[pos];
                volatile int clen = (b0 < 0x80u) ? 1 : ((b0 & 0xE0u) == 0xC0u) ? 2 : ((b0 & 0xF0u) == 0xE0u) ? 3 : 4;
                if (pos + clen > ds->len) { count = -1; break; }
                uint32_t cp = 0;
                if (!px_decode_u8_one(ds->p + pos, clen, &cp)) { count = -1; break; }
                if (cp == 0xFFFDu) {
                    /* Verify whether this byte is genuinely U+FFFD or unmapped. */
                    unsigned char one = (unsigned char)count;
                    rt_val one_b = rt_bytes_from(&one, 1);
                    volatile int mapped = 0;
                    rt_try t2;
                    rt_try_push(&t2);
                    if (RT_SETJMP(t2.jb) == 0) {
                        rt_val r1 = rt_bytes_decode_val(one_b, sargs, 2);
                        if (rt_val_is_str(r1)) {
                            uint32_t cp1 = 0;
                            const rt_str *rs1 = rt_val_str_ptr(r1);
                            if (px_decode_u8_one(rs1->p, rs1->len, &cp1)) {
                                map[count] = (int)cp1;
                                mapped = 1;
                            }
                        }
                        rt_try_top = t2.prev;
                    } else {
                        (void)rt_try_caught(&t2);
                        mapped = 0;
                    }
                    if (!mapped) map[count] = -1;
                } else {
                    map[count] = (int)cp;
                }
                pos += clen;
                count++;
            }
            if (count == 256 && pos == ds->len) {
                for (int i = 0; i < 256; i++) info->map[i] = map[i];
                info->data = NULL;
                info->convert = NULL;
                info->release = NULL;
                status = XML_STATUS_OK;
            }
        }
        rt_try_top = t.prev;
    } else {
        (void)rt_try_caught(&t);
        status = XML_STATUS_ERROR;
    }
    return status;
}

/* ---------- all 22 libexpat callbacks (ALL wrapped in rt_try; NEVER longjmp across libexpat) ---------- */

#define PX_CB_BEGIN(self_ptr) \
    do { \
        if ((self_ptr)->has_exc) return; \
        (self_ptr)->in_callback++; \
        rt_try _px_try; \
        rt_try_push(&_px_try); \
        if (RT_SETJMP(_px_try.jb) == 0) {

#define PX_CB_END(self_ptr) \
            rt_try_top = _px_try.prev; \
            (self_ptr)->in_callback--; \
        } else { \
            (self_ptr)->in_callback--; \
            (self_ptr)->saved_exc = rt_try_caught(&_px_try); \
            (self_ptr)->has_exc = 1; \
            if ((self_ptr)->itself) XML_StopParser((self_ptr)->itself, XML_FALSE); \
        } \
    } while (0)

static void XMLCALL px_cb_start_element(void *userData, const XML_Char *name, const XML_Char **atts)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_START_ELEMENT];
        if (!rt_val_is_none(fn)) {
            int max_attrs = 0;
            if (self->specified_attributes && self->itself) {
                max_attrs = XML_GetSpecifiedAttributeCount(self->itself);
            } else {
                max_attrs = -1;
            }
            rt_val attrs_v;
            if (self->ordered_attributes) {
                rt_list *lst = rt_list_new();
                for (int i = 0; atts && atts[i] != NULL && atts[i + 1] != NULL; i += 2) {
                    if (max_attrs >= 0 && i >= max_attrs) break;
                    rt_list_append(lst, px_intern(self, atts[i]));
                    rt_list_append(lst, sys_cstr(atts[i + 1]));
                }
                attrs_v = rt_val_list(lst);
            } else {
                rt_dict *d = rt_dict_new();
                for (int i = 0; atts && atts[i] != NULL && atts[i + 1] != NULL; i += 2) {
                    if (max_attrs >= 0 && i >= max_attrs) break;
                    rt_dict_set(d, px_intern(self, atts[i]), sys_cstr(atts[i + 1]));
                }
                attrs_v = rt_val_dict(d);
            }
            rt_val args[2] = { px_intern(self, name), attrs_v };
            rt_val_call(fn, args, 2);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_end_element(void *userData, const XML_Char *name)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_END_ELEMENT];
        if (!rt_val_is_none(fn)) {
            rt_val arg = px_intern(self, name);
            rt_val_call(fn, &arg, 1);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_processing_instruction(void *userData, const XML_Char *target, const XML_Char *data)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_PROCESSING_INSTRUCTION];
        if (!rt_val_is_none(fn)) {
            rt_val args[2] = { px_intern(self, target), sys_cstr(data) };
            rt_val_call(fn, args, 2);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_character_data(void *userData, const XML_Char *s, int len)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    if (len <= 0) return;
    PX_CB_BEGIN(self)
        if (self->buffer != NULL) {
            if (self->buffer_used + (int64_t)len > self->buffer_size) {
                px_flush_buffer(self);
                /* Re-check handler & buffer in case the flush callback modified them. */
                if (rt_val_is_none(self->handlers[PX_H_CHARACTER_DATA])) {
                    /* nothing to call */
                } else if (self->buffer == NULL || (int64_t)len >= self->buffer_size) {
                    rt_val arg = px_str_len(s, len);
                    rt_val_call(self->handlers[PX_H_CHARACTER_DATA], &arg, 1);
                } else {
                    memcpy(self->buffer, s, (size_t)len);
                    self->buffer_used = (int64_t)len;
                }
            } else {
                memcpy(self->buffer + self->buffer_used, s, (size_t)len);
                self->buffer_used += (int64_t)len;
            }
        } else {
            rt_val fn = self->handlers[PX_H_CHARACTER_DATA];
            if (!rt_val_is_none(fn)) {
                rt_val arg = px_str_len(s, len);
                rt_val_call(fn, &arg, 1);
            }
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_unparsed_entity_decl(void *userData, const XML_Char *entityName,
                                               const XML_Char *base, const XML_Char *systemId,
                                               const XML_Char *publicId, const XML_Char *notationName)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_UNPARSED_ENTITY_DECL];
        if (!rt_val_is_none(fn)) {
            rt_val args[5] = {
                px_opt_intern(self, entityName),
                px_opt_str(base),
                px_opt_str(systemId),
                px_opt_str(publicId),
                px_opt_intern(self, notationName),
            };
            rt_val_call(fn, args, 5);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_notation_decl(void *userData, const XML_Char *notationName,
                                        const XML_Char *base, const XML_Char *systemId,
                                        const XML_Char *publicId)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_NOTATION_DECL];
        if (!rt_val_is_none(fn)) {
            rt_val args[4] = {
                px_opt_intern(self, notationName),
                px_opt_str(base),
                px_opt_str(systemId),
                px_opt_str(publicId),
            };
            rt_val_call(fn, args, 4);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_start_namespace_decl(void *userData, const XML_Char *prefix, const XML_Char *uri)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_START_NAMESPACE_DECL];
        if (!rt_val_is_none(fn)) {
            rt_val args[2] = { px_opt_intern(self, prefix), px_opt_intern(self, uri) };
            rt_val_call(fn, args, 2);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_end_namespace_decl(void *userData, const XML_Char *prefix)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_END_NAMESPACE_DECL];
        if (!rt_val_is_none(fn)) {
            rt_val arg = px_opt_intern(self, prefix);
            rt_val_call(fn, &arg, 1);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_comment(void *userData, const XML_Char *data)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_COMMENT];
        if (!rt_val_is_none(fn)) {
            rt_val arg = sys_cstr(data);
            rt_val_call(fn, &arg, 1);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_start_cdata_section(void *userData)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_START_CDATA_SECTION];
        if (!rt_val_is_none(fn)) {
            rt_val_call(fn, NULL, 0);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_end_cdata_section(void *userData)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_END_CDATA_SECTION];
        if (!rt_val_is_none(fn)) {
            rt_val_call(fn, NULL, 0);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_default(void *userData, const XML_Char *s, int len)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_DEFAULT];
        if (!rt_val_is_none(fn)) {
            rt_val arg = px_str_len(s, len);
            rt_val_call(fn, &arg, 1);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_default_expand(void *userData, const XML_Char *s, int len)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_DEFAULT_EXPAND];
        if (!rt_val_is_none(fn)) {
            rt_val arg = px_str_len(s, len);
            rt_val_call(fn, &arg, 1);
        }
    PX_CB_END(self);
}

static int XMLCALL px_cb_not_standalone(void *userData)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    if (self->has_exc) return XML_STATUS_ERROR;
    volatile int rc = XML_STATUS_OK;
    self->in_callback++;
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_NOT_STANDALONE];
        if (!rt_val_is_none(fn)) {
            rt_val res = rt_val_call(fn, NULL, 0);
            rc = (int)px_int_arg(res);
        }
        rt_try_top = t.prev;
        self->in_callback--;
    } else {
        self->in_callback--;
        self->saved_exc = rt_try_caught(&t);
        self->has_exc = 1;
        if (self->itself) XML_StopParser(self->itself, XML_FALSE);
        rc = XML_STATUS_ERROR;
    }
    return rc;
}

static int XMLCALL px_cb_external_entity_ref(XML_Parser parser, const XML_Char *context,
                                             const XML_Char *base, const XML_Char *systemId,
                                             const XML_Char *publicId)
{
    px_parser_obj *self = (px_parser_obj *)XML_GetUserData(parser);
    if (!self || self->has_exc) return XML_STATUS_ERROR;
    volatile int rc = XML_STATUS_ERROR;
    self->in_callback++;
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_EXTERNAL_ENTITY_REF];
        if (!rt_val_is_none(fn)) {
            rt_val args[4] = {
                px_opt_str(context),
                px_opt_str(base),
                px_opt_str(systemId),
                px_opt_str(publicId),
            };
            rt_val res = rt_val_call(fn, args, 4);
            rc = rt_val_truthy(res) ? XML_STATUS_OK : XML_STATUS_ERROR;
        }
        rt_try_top = t.prev;
        self->in_callback--;
    } else {
        self->in_callback--;
        self->saved_exc = rt_try_caught(&t);
        self->has_exc = 1;
        if (self->itself) XML_StopParser(self->itself, XML_FALSE);
        rc = XML_STATUS_ERROR;
    }
    return rc;
}

static void XMLCALL px_cb_start_doctype_decl(void *userData, const XML_Char *doctypeName,
                                             const XML_Char *systemId, const XML_Char *publicId,
                                             int has_internal_subset)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_START_DOCTYPE_DECL];
        if (!rt_val_is_none(fn)) {
            rt_val args[4] = {
                px_opt_intern(self, doctypeName),
                px_opt_str(systemId),
                px_opt_str(publicId),
                rt_val_int(has_internal_subset),
            };
            rt_val_call(fn, args, 4);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_end_doctype_decl(void *userData)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_END_DOCTYPE_DECL];
        if (!rt_val_is_none(fn)) {
            rt_val_call(fn, NULL, 0);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_entity_decl(void *userData, const XML_Char *entityName,
                                      int is_parameter_entity, const XML_Char *value,
                                      int value_length, const XML_Char *base,
                                      const XML_Char *systemId, const XML_Char *publicId,
                                      const XML_Char *notationName)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_ENTITY_DECL];
        if (!rt_val_is_none(fn)) {
            rt_val val_v = value ? px_str_len(value, value_length) : rt_val_none();
            rt_val args[7] = {
                px_opt_intern(self, entityName),
                rt_val_int(is_parameter_entity),
                val_v,
                px_opt_str(base),
                px_opt_str(systemId),
                px_opt_str(publicId),
                px_opt_str(notationName),
            };
            rt_val_call(fn, args, 7);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_xml_decl(void *userData, const XML_Char *version,
                                   const XML_Char *encoding, int standalone)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_XML_DECL];
        if (!rt_val_is_none(fn)) {
            rt_val args[3] = {
                px_opt_str(version),
                px_opt_str(encoding),
                rt_val_int(standalone),
            };
            rt_val_call(fn, args, 3);
        }
    PX_CB_END(self);
}

static rt_val px_conv_content_model(const XML_Content *m)
{
    rt_tuple *children;
    if (m->numchildren > 0) {
        children = rt_tuple_new((int64_t)m->numchildren);
        for (unsigned int i = 0; i < m->numchildren; i++) {
            children->items[i] = px_conv_content_model(&m->children[i]);
        }
    } else {
        children = rt_tuple_empty();
    }
    rt_val items[4] = {
        rt_val_int((rt_int)m->type),
        rt_val_int((rt_int)m->quant),
        px_opt_str(m->name),
        rt_val_tuple(children),
    };
    return rt_val_tuple(rt_tuple_from(4, items));
}

static void XMLCALL px_cb_element_decl(void *userData, const XML_Char *name, XML_Content *model)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    if (self->has_exc) {
        if (self->itself && model) XML_FreeContentModel(self->itself, model);
        return;
    }
    XML_Content *volatile vmodel = model;
    self->in_callback++;
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_ELEMENT_DECL];
        if (!rt_val_is_none(fn)) {
            rt_val mval = vmodel ? px_conv_content_model(vmodel) : rt_val_none();
            if (self->itself && vmodel) {
                XML_FreeContentModel(self->itself, vmodel);
                vmodel = NULL;
            }
            rt_val args[2] = { px_opt_intern(self, name), mval };
            rt_val_call(fn, args, 2);
        } else if (self->itself && vmodel) {
            XML_FreeContentModel(self->itself, vmodel);
            vmodel = NULL;
        }
        rt_try_top = t.prev;
        self->in_callback--;
    } else {
        self->in_callback--;
        if (self->itself && vmodel) XML_FreeContentModel(self->itself, vmodel);
        self->saved_exc = rt_try_caught(&t);
        self->has_exc = 1;
        if (self->itself) XML_StopParser(self->itself, XML_FALSE);
    }
}

static void XMLCALL px_cb_attlist_decl(void *userData, const XML_Char *elname,
                                       const XML_Char *attname, const XML_Char *att_type,
                                       const XML_Char *dflt, int isrequired)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_ATTLIST_DECL];
        if (!rt_val_is_none(fn)) {
            rt_val args[5] = {
                px_opt_intern(self, elname),
                px_opt_intern(self, attname),
                px_opt_intern(self, att_type),
                px_opt_str(dflt),
                rt_val_int(isrequired),
            };
            rt_val_call(fn, args, 5);
        }
    PX_CB_END(self);
}

static void XMLCALL px_cb_skipped_entity(void *userData, const XML_Char *entityName, int is_parameter_entity)
{
    px_parser_obj *self = (px_parser_obj *)userData;
    PX_CB_BEGIN(self)
        px_flush_buffer(self);
        rt_val fn = self->handlers[PX_H_SKIPPED_ENTITY];
        if (!rt_val_is_none(fn)) {
            rt_val args[2] = { px_opt_intern(self, entityName), rt_val_int(is_parameter_entity) };
            rt_val_call(fn, args, 2);
        }
    PX_CB_END(self);
}

/* Synchronize handler slot `idx` with libexpat (uses switch, no function-ptr to void* casts). */
static void px_sync_handler(px_parser_obj *self, int idx)
{
    if (!self->itself) return;
    int on = !rt_val_is_none(self->handlers[idx]);
    switch (idx) {
    case PX_H_START_ELEMENT:
        XML_SetStartElementHandler(self->itself, on ? px_cb_start_element : NULL);
        break;
    case PX_H_END_ELEMENT:
        XML_SetEndElementHandler(self->itself, on ? px_cb_end_element : NULL);
        break;
    case PX_H_PROCESSING_INSTRUCTION:
        XML_SetProcessingInstructionHandler(self->itself, on ? px_cb_processing_instruction : NULL);
        break;
    case PX_H_CHARACTER_DATA:
        XML_SetCharacterDataHandler(self->itself, on ? px_cb_character_data : NULL);
        break;
    case PX_H_UNPARSED_ENTITY_DECL:
        XML_SetUnparsedEntityDeclHandler(self->itself, on ? px_cb_unparsed_entity_decl : NULL);
        break;
    case PX_H_NOTATION_DECL:
        XML_SetNotationDeclHandler(self->itself, on ? px_cb_notation_decl : NULL);
        break;
    case PX_H_START_NAMESPACE_DECL:
        XML_SetStartNamespaceDeclHandler(self->itself, on ? px_cb_start_namespace_decl : NULL);
        break;
    case PX_H_END_NAMESPACE_DECL:
        XML_SetEndNamespaceDeclHandler(self->itself, on ? px_cb_end_namespace_decl : NULL);
        break;
    case PX_H_COMMENT:
        XML_SetCommentHandler(self->itself, on ? px_cb_comment : NULL);
        break;
    case PX_H_START_CDATA_SECTION:
        XML_SetStartCdataSectionHandler(self->itself, on ? px_cb_start_cdata_section : NULL);
        break;
    case PX_H_END_CDATA_SECTION:
        XML_SetEndCdataSectionHandler(self->itself, on ? px_cb_end_cdata_section : NULL);
        break;
    case PX_H_DEFAULT:
        XML_SetDefaultHandler(self->itself, on ? px_cb_default : NULL);
        break;
    case PX_H_DEFAULT_EXPAND:
        XML_SetDefaultHandlerExpand(self->itself, on ? px_cb_default_expand : NULL);
        break;
    case PX_H_NOT_STANDALONE:
        XML_SetNotStandaloneHandler(self->itself, on ? px_cb_not_standalone : NULL);
        break;
    case PX_H_EXTERNAL_ENTITY_REF:
        XML_SetExternalEntityRefHandler(self->itself, on ? px_cb_external_entity_ref : NULL);
        break;
    case PX_H_START_DOCTYPE_DECL:
        XML_SetStartDoctypeDeclHandler(self->itself, on ? px_cb_start_doctype_decl : NULL);
        break;
    case PX_H_END_DOCTYPE_DECL:
        XML_SetEndDoctypeDeclHandler(self->itself, on ? px_cb_end_doctype_decl : NULL);
        break;
    case PX_H_ENTITY_DECL:
        XML_SetEntityDeclHandler(self->itself, on ? px_cb_entity_decl : NULL);
        break;
    case PX_H_XML_DECL:
        XML_SetXmlDeclHandler(self->itself, on ? px_cb_xml_decl : NULL);
        break;
    case PX_H_ELEMENT_DECL:
        XML_SetElementDeclHandler(self->itself, on ? px_cb_element_decl : NULL);
        break;
    case PX_H_ATTLIST_DECL:
        XML_SetAttlistDeclHandler(self->itself, on ? px_cb_attlist_decl : NULL);
        break;
    case PX_H_SKIPPED_ENTITY:
        XML_SetSkippedEntityHandler(self->itself, on ? px_cb_skipped_entity : NULL);
        break;
    default:
        break;
    }
}

/* ---------- parser allocation & finalization ---------- */

static px_parser_obj *px_alloc_parser(XML_Parser xp, rt_val intern_dict)
{
    px_init_classes();
    px_parser_obj *self = (px_parser_obj *)rt_obj_new(&px_parser_class, sizeof(px_parser_obj));
    for (int i = 0; i < PX_NUM_HANDLERS; i++) {
        self->handlers[i] = rt_val_none();
    }
    self->intern = intern_dict;
    self->saved_exc = rt_val_none();
    self->itself = xp;
    self->buffer = NULL;
    self->buffer_size = PX_DEFAULT_BUFFER_SIZE;
    self->buffer_used = 0;
    self->has_exc = 0;
    self->in_callback = 0;
    self->ordered_attributes = 0;
    self->specified_attributes = 0;
    self->namespace_prefixes = 0;
    self->reparse_deferral = 1;
    XML_SetUserData(xp, self);
    XML_SetUnknownEncodingHandler(xp, px_cb_unknown_encoding, NULL);
    return self;
}

static rt_val px_parser_no_construct(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    rt_fail("TypeError", "cannot create 'pyexpat.xmlparser' instances");
}

static rt_val px_parser_del(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "__del__");
    if (self->itself) {
        XML_Parser xp = self->itself;
        self->itself = NULL;
        XML_ParserFree(xp);
    }
    return rt_val_none();
}

/* ---------- parser methods ---------- */

static enum XML_Status px_feed_bytes(px_parser_obj *self, const char *data, int64_t len, int isfinal)
{
    if (len == 0) {
        return XML_Parse(self->itself, "", 0, isfinal);
    }
    const char *p = data;
    int64_t rem = len;
    while (rem > 0) {
        int chunk = (rem > (int64_t)INT_MAX) ? INT_MAX : (int)rem;
        int last = (rem == (int64_t)chunk) ? isfinal : 0;
        enum XML_Status rv = XML_Parse(self->itself, p, chunk, last);
        if (self->has_exc || rv != XML_STATUS_OK) return rv;
        p += chunk;
        rem -= chunk;
    }
    return XML_STATUS_OK;
}

static rt_val px_m_parse(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "Parse");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "Parse() takes from 1 to 2 positional arguments (%lld given)", (long long)(n - 1));
    if (!self->itself) px_raise_msg("parser has been freed");
    volatile rt_val keep_self = a[0];
    volatile rt_val keep_data = a[1];
    int isfinal = (n >= 3) ? (rt_val_truthy(a[2]) ? 1 : 0) : 0;
    const char *ptr = NULL;
    int64_t len = 0;
    if (rt_val_is_str(a[1])) {
        const rt_str *s = rt_val_str_ptr(a[1]);
        ptr = s->p;
        len = s->len;
    } else {
        const unsigned char *bp = NULL;
        if (!by_flat(a[1], &bp, &len)) {
            rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(a[1]));
        }
        ptr = (const char *)bp;
    }
    self->has_exc = 0;
    self->saved_exc = rt_val_none();
    enum XML_Status rv = px_feed_bytes(self, ptr, len, isfinal);
    (void)keep_self;
    (void)keep_data;
    px_check_saved_exc(self);
    if (rv != XML_STATUS_OK) {
        px_seterror(self, XML_GetErrorCode(self->itself));
    }
    px_flush_buffer(self);
    return rt_val_int(1);
}

static rt_val px_m_parsefile(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "ParseFile");
    if (n != 2) rt_fail_fmt("TypeError", "ParseFile() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    if (!self->itself) px_raise_msg("parser has been freed");
    volatile rt_val keep_self = a[0];
    rt_val read_fn = rt_val_getattr(a[1], rt_name_c("read"));
    rt_val chunk_sz = rt_val_int(PX_PARSEFILE_CHUNK);
    self->has_exc = 0;
    self->saved_exc = rt_val_none();
    for (;;) {
        rt_val chunk = rt_val_call(read_fn, &chunk_sz, 1);
        volatile rt_val keep_chunk = chunk;
        const unsigned char *bp = NULL;
        int64_t len = 0;
        if (!by_flat(chunk, &bp, &len)) {
            rt_fail_fmt("TypeError", "read() did not return a bytes object (type=%s)", tag_name(chunk));
        }
        int isfinal = (len == 0) ? 1 : 0;
        enum XML_Status rv = px_feed_bytes(self, (const char *)bp, len, isfinal);
        (void)keep_chunk;
        px_check_saved_exc(self);
        if (rv != XML_STATUS_OK) {
            px_seterror(self, XML_GetErrorCode(self->itself));
        }
        if (isfinal) break;
    }
    (void)keep_self;
    px_flush_buffer(self);
    return rt_val_int(1);
}

static rt_val px_m_setbase(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "SetBase");
    if (n != 2) rt_fail_fmt("TypeError", "SetBase() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    const char *base = px_str_cstr_no_nul(a[1], "SetBase() argument 1");
    if (XML_SetBase(self->itself, base) == 0) {
        rt_fail("MemoryError", "");
    }
    return rt_val_none();
}

static rt_val px_m_getbase(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "GetBase");
    if (n != 1) rt_fail_fmt("TypeError", "GetBase() takes no arguments (%lld given)", (long long)(n - 1));
    return px_opt_str(XML_GetBase(self->itself));
}

static rt_val px_m_external_entity_parser_create(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "ExternalEntityParserCreate");
    if (n < 2 || n > 3) {
        rt_fail_fmt("TypeError", "ExternalEntityParserCreate() takes from 1 to 2 positional arguments (%lld given)", (long long)(n - 1));
    }
    const char *context = NULL;
    if (!rt_val_is_none(a[1])) {
        context = px_str_cstr_no_nul(a[1], "ExternalEntityParserCreate() argument 1");
    }
    const char *encoding = NULL;
    if (n >= 3 && !rt_val_is_none(a[2])) {
        encoding = px_str_cstr_no_nul(a[2], "ExternalEntityParserCreate() argument 2");
    }
    XML_Parser ep = XML_ExternalEntityParserCreate(self->itself, context, encoding);
    if (!ep) rt_fail("MemoryError", "");
    px_parser_obj *child = px_alloc_parser(ep, self->intern);
    child->buffer_size = self->buffer_size;
    if (self->buffer != NULL) {
        child->buffer = (char *)rt_alloc_atomic((size_t)child->buffer_size);
        child->buffer_used = 0;
    }
    child->ordered_attributes = self->ordered_attributes;
    child->specified_attributes = self->specified_attributes;
    child->namespace_prefixes = self->namespace_prefixes;
    child->reparse_deferral = self->reparse_deferral;
    if (child->namespace_prefixes) XML_SetReturnNSTriplet(child->itself, 1);
    /* Copy handlers and synchronize them to the child parser (DefaultHandlerExpand after DefaultHandler). */
    for (int i = 0; i < PX_NUM_HANDLERS; i++) {
        child->handlers[i] = self->handlers[i];
        if (!rt_val_is_none(child->handlers[i])) {
            px_sync_handler(child, i);
        }
    }
    return rt_val_obj(&child->hdr);
}

static rt_val px_m_set_param_entity_parsing(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "SetParamEntityParsing");
    if (n != 2) rt_fail_fmt("TypeError", "SetParamEntityParsing() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    int flag = (int)px_int_arg(a[1]);
    int rc = XML_SetParamEntityParsing(self->itself, (enum XML_ParamEntityParsing)flag);
    return rt_val_int(rc);
}

static rt_val px_m_use_foreign_dtd(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "UseForeignDTD");
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "UseForeignDTD() takes at most 1 argument (%lld given)", (long long)(n - 1));
    int flag = (n >= 2) ? (rt_val_truthy(a[1]) ? 1 : 0) : 1;
    enum XML_Error rc = XML_UseForeignDTD(self->itself, flag ? XML_TRUE : XML_FALSE);
    if (rc != XML_ERROR_NONE) {
        px_seterror(self, rc);
    }
    return rt_val_none();
}

static rt_val px_m_get_input_context(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "GetInputContext");
    if (n != 1) rt_fail_fmt("TypeError", "GetInputContext() takes no arguments (%lld given)", (long long)(n - 1));
    if (self->in_callback <= 0) return rt_val_none();
    int64_t offset = 0;
    int64_t size = 0;
    const char *buf = px_get_input_ctx(self->itself, &offset, &size);
    if (!buf || offset < 0 || size < offset) return rt_val_none();
    return rt_bytes_from(buf + offset, size - offset);
}

static rt_val px_m_set_reparse_deferral(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "SetReparseDeferralEnabled");
    if (n != 2) rt_fail_fmt("TypeError", "SetReparseDeferralEnabled() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    int en = rt_val_truthy(a[1]) ? 1 : 0;
    self->reparse_deferral = en;
#if PX_EXPAT_VER >= 20600
    XML_SetReparseDeferralEnabled(self->itself, en ? XML_TRUE : XML_FALSE);
#endif
    return rt_val_none();
}

static rt_val px_m_get_reparse_deferral(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "GetReparseDeferralEnabled");
    if (n != 1) rt_fail_fmt("TypeError", "GetReparseDeferralEnabled() takes no arguments (%lld given)", (long long)(n - 1));
    return rt_val_bool(self->reparse_deferral != 0);
}

static rt_val px_m_set_blap_max_amp(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "SetBillionLaughsAttackProtectionMaximumAmplification");
    if (n != 2) rt_fail_fmt("TypeError", "SetBillionLaughsAttackProtectionMaximumAmplification() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    double factor = px_float_arg(a[1]);
#if PX_EXPAT_VER >= 20400 && (defined(XML_DTD) || (defined(XML_GE) && XML_GE == 1))
    if (!XML_SetBillionLaughsAttackProtectionMaximumAmplification(self->itself, (float)factor)) {
        px_raise_msg("'max_factor' must be at least 1.0");
    }
#else
    if (isnan(factor) || factor < 1.0) px_raise_msg("'max_factor' must be at least 1.0");
#endif
    return rt_val_none();
}

static rt_val px_m_set_blap_threshold(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "SetBillionLaughsAttackProtectionActivationThreshold");
    if (n != 2) rt_fail_fmt("TypeError", "SetBillionLaughsAttackProtectionActivationThreshold() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    unsigned long long thresh = px_ull_arg(a[1]);
#if PX_EXPAT_VER >= 20400 && (defined(XML_DTD) || (defined(XML_GE) && XML_GE == 1))
    XML_SetBillionLaughsAttackProtectionActivationThreshold(self->itself, thresh);
#else
    (void)thresh;
#endif
    return rt_val_none();
}

static rt_val px_m_set_at_max_amp(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "SetAllocTrackerMaximumAmplification");
    if (n != 2) rt_fail_fmt("TypeError", "SetAllocTrackerMaximumAmplification() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    double factor = px_float_arg(a[1]);
#if PX_EXPAT_VER >= 20702 && (defined(XML_DTD) || (defined(XML_GE) && XML_GE == 1))
    if (!XML_SetAllocTrackerMaximumAmplification(self->itself, (float)factor)) {
        px_raise_msg("'max_factor' must be at least 1.0");
    }
#else
    if (isnan(factor) || factor < 1.0) px_raise_msg("'max_factor' must be at least 1.0");
#endif
    return rt_val_none();
}

static rt_val px_m_set_at_threshold(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "SetAllocTrackerActivationThreshold");
    if (n != 2) rt_fail_fmt("TypeError", "SetAllocTrackerActivationThreshold() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    unsigned long long thresh = px_ull_arg(a[1]);
#if PX_EXPAT_VER >= 20702 && (defined(XML_DTD) || (defined(XML_GE) && XML_GE == 1))
    XML_SetAllocTrackerActivationThreshold(self->itself, thresh);
#else
    (void)thresh;
#endif
    return rt_val_none();
}

/* ---------- parser properties (read-only & read-write) ---------- */

static rt_val px_p_buffer_text_get(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "buffer_text");
    return rt_val_bool(self->buffer != NULL);
}

static rt_val px_p_buffer_text_set(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "buffer_text");
    if (n != 2) rt_fail("TypeError", "expected 2 arguments");
    int on = rt_val_truthy(a[1]) ? 1 : 0;
    if (on) {
        if (self->buffer == NULL) {
            self->buffer = (char *)rt_alloc_atomic((size_t)self->buffer_size);
            self->buffer_used = 0;
        }
    } else {
        if (self->buffer != NULL) {
            px_flush_buffer(self);
            self->buffer = NULL;
            self->buffer_used = 0;
        }
    }
    return rt_val_none();
}

static rt_val px_p_buffer_size_get(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "buffer_size");
    return rt_val_int(self->buffer_size);
}

static rt_val px_p_buffer_size_set(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "buffer_size");
    if (n != 2) rt_fail("TypeError", "expected 2 arguments");
    if (!rt_val_is_int(a[1]) && !rt_val_is_bool(a[1]) && !rt_val_is_big(a[1])) {
        rt_fail("TypeError", "buffer_size must be an integer");
    }
    int64_t nv = px_int_arg(a[1]);
    if (nv <= 0) {
        rt_fail("ValueError", "buffer_size must be greater than zero");
    }
    if (nv > (int64_t)INT_MAX) {
        rt_fail("OverflowError", "buffer_size too large");
    }
    if (self->buffer != NULL) {
        px_flush_buffer(self);
        self->buffer = (char *)rt_alloc_atomic((size_t)nv);
        self->buffer_used = 0;
    }
    self->buffer_size = nv;
    return rt_val_none();
}

static rt_val px_p_buffer_used_get(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "buffer_used");
    return rt_val_int(self->buffer_used);
}

static rt_val px_p_ordered_attrs_get(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "ordered_attributes");
    return rt_val_bool(self->ordered_attributes != 0);
}

static rt_val px_p_ordered_attrs_set(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "ordered_attributes");
    if (n != 2) rt_fail("TypeError", "expected 2 arguments");
    self->ordered_attributes = rt_val_truthy(a[1]) ? 1 : 0;
    return rt_val_none();
}

static rt_val px_p_specified_attrs_get(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "specified_attributes");
    return rt_val_bool(self->specified_attributes != 0);
}

static rt_val px_p_specified_attrs_set(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "specified_attributes");
    if (n != 2) rt_fail("TypeError", "expected 2 arguments");
    self->specified_attributes = rt_val_truthy(a[1]) ? 1 : 0;
    return rt_val_none();
}

static rt_val px_p_ns_prefixes_get(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "namespace_prefixes");
    return rt_val_bool(self->namespace_prefixes != 0);
}

static rt_val px_p_ns_prefixes_set(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "namespace_prefixes");
    if (n != 2) rt_fail("TypeError", "expected 2 arguments");
    int on = rt_val_truthy(a[1]) ? 1 : 0;
    self->namespace_prefixes = on;
    if (self->itself) XML_SetReturnNSTriplet(self->itself, on);
    return rt_val_none();
}

static rt_val px_p_intern_get(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "intern");
    return self->intern;
}

static rt_val px_p_cur_line_get(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "CurrentLineNumber");
    return rt_val_int((rt_int)px_get_line(self->itself));
}

static rt_val px_p_cur_col_get(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "CurrentColumnNumber");
    return rt_val_int((rt_int)px_get_col(self->itself));
}

static rt_val px_p_cur_byte_get(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "CurrentByteIndex");
    return rt_val_int((rt_int)px_get_byte_idx(self->itself));
}

static rt_val px_p_err_code_get(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "ErrorCode");
    return rt_val_int((rt_int)XML_GetErrorCode(self->itself));
}

static rt_val px_p_err_line_get(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "ErrorLineNumber");
    return rt_val_int((rt_int)px_get_line(self->itself));
}

static rt_val px_p_err_col_get(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "ErrorColumnNumber");
    return rt_val_int((rt_int)px_get_col(self->itself));
}

static rt_val px_p_err_byte_get(rt_val *a, int64_t n)
{
    px_parser_obj *self = px_self(a, n, "ErrorByteIndex");
    return rt_val_int((rt_int)px_get_byte_idx(self->itself));
}

/* ---------- handler property getters & setters (22 handlers) ---------- */

#define PX_DEF_HANDLER_PROP(cname, idx_enum, pyname) \
    static rt_val px_hg_##cname(rt_val *a, int64_t n) \
    { \
        px_parser_obj *self = px_self(a, n, pyname); \
        return self->handlers[(idx_enum)]; \
    } \
    static rt_val px_hs_##cname(rt_val *a, int64_t n) \
    { \
        px_parser_obj *self = px_self(a, n, pyname); \
        if (n != 2) rt_fail("TypeError", "expected 2 arguments"); \
        if ((idx_enum) == PX_H_CHARACTER_DATA) px_flush_buffer(self); \
        self->handlers[(idx_enum)] = a[1]; \
        px_sync_handler(self, (idx_enum)); \
        return rt_val_none(); \
    } \
    SYS_FUNC(pxf_hg_##cname, px_hg_##cname, "xmlparser." pyname); \
    SYS_FUNC(pxf_hs_##cname, px_hs_##cname, "xmlparser." pyname)

PX_DEF_HANDLER_PROP(start_el, PX_H_START_ELEMENT, "StartElementHandler");
PX_DEF_HANDLER_PROP(end_el, PX_H_END_ELEMENT, "EndElementHandler");
PX_DEF_HANDLER_PROP(pi, PX_H_PROCESSING_INSTRUCTION, "ProcessingInstructionHandler");
PX_DEF_HANDLER_PROP(char_data, PX_H_CHARACTER_DATA, "CharacterDataHandler");
PX_DEF_HANDLER_PROP(unparsed_ent, PX_H_UNPARSED_ENTITY_DECL, "UnparsedEntityDeclHandler");
PX_DEF_HANDLER_PROP(notation, PX_H_NOTATION_DECL, "NotationDeclHandler");
PX_DEF_HANDLER_PROP(start_ns, PX_H_START_NAMESPACE_DECL, "StartNamespaceDeclHandler");
PX_DEF_HANDLER_PROP(end_ns, PX_H_END_NAMESPACE_DECL, "EndNamespaceDeclHandler");
PX_DEF_HANDLER_PROP(comment, PX_H_COMMENT, "CommentHandler");
PX_DEF_HANDLER_PROP(start_cdata, PX_H_START_CDATA_SECTION, "StartCdataSectionHandler");
PX_DEF_HANDLER_PROP(end_cdata, PX_H_END_CDATA_SECTION, "EndCdataSectionHandler");
PX_DEF_HANDLER_PROP(def, PX_H_DEFAULT, "DefaultHandler");
PX_DEF_HANDLER_PROP(def_expand, PX_H_DEFAULT_EXPAND, "DefaultHandlerExpand");
PX_DEF_HANDLER_PROP(not_standalone, PX_H_NOT_STANDALONE, "NotStandaloneHandler");
PX_DEF_HANDLER_PROP(ext_ent_ref, PX_H_EXTERNAL_ENTITY_REF, "ExternalEntityRefHandler");
PX_DEF_HANDLER_PROP(start_doctype, PX_H_START_DOCTYPE_DECL, "StartDoctypeDeclHandler");
PX_DEF_HANDLER_PROP(end_doctype, PX_H_END_DOCTYPE_DECL, "EndDoctypeDeclHandler");
PX_DEF_HANDLER_PROP(entity_decl, PX_H_ENTITY_DECL, "EntityDeclHandler");
PX_DEF_HANDLER_PROP(xml_decl, PX_H_XML_DECL, "XmlDeclHandler");
PX_DEF_HANDLER_PROP(element_decl, PX_H_ELEMENT_DECL, "ElementDeclHandler");
PX_DEF_HANDLER_PROP(attlist_decl, PX_H_ATTLIST_DECL, "AttlistDeclHandler");
PX_DEF_HANDLER_PROP(skipped_ent, PX_H_SKIPPED_ENTITY, "SkippedEntityHandler");

#undef PX_DEF_HANDLER_PROP

/* ---------- module functions ---------- */

static rt_val px_fn_parser_create(rt_val *a, int64_t n)
{
    if (n > 3) rt_fail_fmt("TypeError", "ParserCreate() takes at most 3 arguments (%lld given)", (long long)n);
    const char *encoding = NULL;
    int use_ns = 0;
    char sep_char = '\0';
    rt_val intern_dict = rt_val_none();

    if (n >= 1 && !rt_val_is_none(a[0])) {
        if (!rt_val_is_str(a[0])) {
            rt_fail_fmt("TypeError", "ParserCreate() argument 'encoding' must be str or None, not %s", tag_name(a[0]));
        }
        encoding = px_str_cstr_no_nul(a[0], "ParserCreate() argument 'encoding'");
    }
    if (n >= 2 && !rt_val_is_none(a[1])) {
        if (!rt_val_is_str(a[1])) {
            rt_fail_fmt("TypeError", "ParserCreate() argument 'namespace_separator' must be str or None, not %s", tag_name(a[1]));
        }
        const rt_str *ss = rt_val_str_ptr(a[1]);
        if (ss->len == 0) {
            use_ns = 1;
            sep_char = '\0';
        } else if (ss->len == 1 && (unsigned char)ss->p[0] < 0x80u) {
            use_ns = 1;
            sep_char = ss->p[0];
        } else {
            rt_fail("ValueError", "namespace_separator must be at most one character, omitted, or None");
        }
    }
    if (n >= 3 && !rt_val_is_none(a[2])) {
        if (!rt_val_is_dict(a[2])) {
            rt_fail("TypeError", "intern must be a dictionary");
        }
        intern_dict = a[2];
    } else {
        intern_dict = rt_val_dict(rt_dict_new());
    }

    XML_Parser xp = use_ns ? XML_ParserCreateNS(encoding, (XML_Char)sep_char) : XML_ParserCreate(encoding);
    if (!xp) rt_fail("MemoryError", "");
    px_parser_obj *self = px_alloc_parser(xp, intern_dict);
    return rt_val_obj(&self->hdr);
}

static rt_val px_fn_error_string(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "ErrorString() takes exactly 1 argument (%lld given)", (long long)n);
    int64_t code = px_int_arg(a[0]);
    if (code <= 0 || code > INT_MAX) return rt_val_none();
    const char *s = XML_ErrorString((enum XML_Error)(int)code);
    return s ? sys_cstr(s) : rt_val_none();
}

/* ---------- static rt_func descriptors & class wiring ---------- */

static rt_val px_create_defs[3] = { RT_VAL_NONE_INIT, RT_VAL_NONE_INIT, RT_VAL_NONE_INIT };
static const char *const px_create_pnames[3] = { "encoding", "namespace_separator", "intern" };
static rt_func pxf_parser_create = {
    .fn = px_fn_parser_create,
    .name = "ParserCreate",
    .nparams = 3,
    .ndefaults = 3,
    .defaults = px_create_defs,
    .pnames = px_create_pnames,
};

static const char *const px_errstr_pnames[1] = { "code" };
static rt_func pxf_error_string = {
    .fn = px_fn_error_string,
    .name = "ErrorString",
    .nparams = 1,
    .ndefaults = 0,
    .defaults = NULL,
    .pnames = px_errstr_pnames,
};

static rt_val px_parse_defs[1] = { RT_VAL_BOOL_INIT(0) };
static const char *const px_parse_pnames[3] = { "self", "data", "isfinal" };
static rt_func pxf_m_parse = {
    .fn = px_m_parse,
    .name = "xmlparser.Parse",
    .nparams = 3,
    .ndefaults = 1,
    .defaults = px_parse_defs,
    .pnames = px_parse_pnames,
};

static rt_val px_ext_defs[1] = { RT_VAL_NONE_INIT };
static const char *const px_ext_pnames[3] = { "self", "context", "encoding" };
static rt_func pxf_m_ext_create = {
    .fn = px_m_external_entity_parser_create,
    .name = "xmlparser.ExternalEntityParserCreate",
    .nparams = 3,
    .ndefaults = 1,
    .defaults = px_ext_defs,
    .pnames = px_ext_pnames,
};

static rt_val px_dtd_defs[1] = { RT_VAL_BOOL_INIT(1) };
static const char *const px_dtd_pnames[2] = { "self", "flag" };
static rt_func pxf_m_use_foreign_dtd = {
    .fn = px_m_use_foreign_dtd,
    .name = "xmlparser.UseForeignDTD",
    .nparams = 2,
    .ndefaults = 1,
    .defaults = px_dtd_defs,
    .pnames = px_dtd_pnames,
};

SYS_FUNC(pxf_m_del, px_parser_del, "xmlparser.__del__");
SYS_FUNC(pxf_m_parsefile, px_m_parsefile, "xmlparser.ParseFile");
SYS_FUNC(pxf_m_setbase, px_m_setbase, "xmlparser.SetBase");
SYS_FUNC(pxf_m_getbase, px_m_getbase, "xmlparser.GetBase");
SYS_FUNC(pxf_m_set_param_ent, px_m_set_param_entity_parsing, "xmlparser.SetParamEntityParsing");
SYS_FUNC(pxf_m_get_input_ctx, px_m_get_input_context, "xmlparser.GetInputContext");
SYS_FUNC(pxf_m_set_reparse, px_m_set_reparse_deferral, "xmlparser.SetReparseDeferralEnabled");
SYS_FUNC(pxf_m_get_reparse, px_m_get_reparse_deferral, "xmlparser.GetReparseDeferralEnabled");
SYS_FUNC(pxf_m_set_blap_amp, px_m_set_blap_max_amp, "xmlparser.SetBillionLaughsAttackProtectionMaximumAmplification");
SYS_FUNC(pxf_m_set_blap_thr, px_m_set_blap_threshold, "xmlparser.SetBillionLaughsAttackProtectionActivationThreshold");
SYS_FUNC(pxf_m_set_at_amp, px_m_set_at_max_amp, "xmlparser.SetAllocTrackerMaximumAmplification");
SYS_FUNC(pxf_m_set_at_thr, px_m_set_at_threshold, "xmlparser.SetAllocTrackerActivationThreshold");

SYS_FUNC(pxf_p_buftext_g, px_p_buffer_text_get, "xmlparser.buffer_text");
SYS_FUNC(pxf_p_buftext_s, px_p_buffer_text_set, "xmlparser.buffer_text");
SYS_FUNC(pxf_p_bufsize_g, px_p_buffer_size_get, "xmlparser.buffer_size");
SYS_FUNC(pxf_p_bufsize_s, px_p_buffer_size_set, "xmlparser.buffer_size");
SYS_FUNC(pxf_p_bufused_g, px_p_buffer_used_get, "xmlparser.buffer_used");
SYS_FUNC(pxf_p_ord_g, px_p_ordered_attrs_get, "xmlparser.ordered_attributes");
SYS_FUNC(pxf_p_ord_s, px_p_ordered_attrs_set, "xmlparser.ordered_attributes");
SYS_FUNC(pxf_p_spec_g, px_p_specified_attrs_get, "xmlparser.specified_attributes");
SYS_FUNC(pxf_p_spec_s, px_p_specified_attrs_set, "xmlparser.specified_attributes");
SYS_FUNC(pxf_p_nspfx_g, px_p_ns_prefixes_get, "xmlparser.namespace_prefixes");
SYS_FUNC(pxf_p_nspfx_s, px_p_ns_prefixes_set, "xmlparser.namespace_prefixes");
SYS_FUNC(pxf_p_intern_g, px_p_intern_get, "xmlparser.intern");
SYS_FUNC(pxf_p_cur_line, px_p_cur_line_get, "xmlparser.CurrentLineNumber");
SYS_FUNC(pxf_p_cur_col, px_p_cur_col_get, "xmlparser.CurrentColumnNumber");
SYS_FUNC(pxf_p_cur_byte, px_p_cur_byte_get, "xmlparser.CurrentByteIndex");
SYS_FUNC(pxf_p_err_code, px_p_err_code_get, "xmlparser.ErrorCode");
SYS_FUNC(pxf_p_err_line, px_p_err_line_get, "xmlparser.ErrorLineNumber");
SYS_FUNC(pxf_p_err_col, px_p_err_col_get, "xmlparser.ErrorColumnNumber");
SYS_FUNC(pxf_p_err_byte, px_p_err_byte_get, "xmlparser.ErrorByteIndex");

static rt_slot px_parser_slots[] = {
    IOS("__del__", pxf_m_del),
    IOS("Parse", pxf_m_parse),
    IOS("ParseFile", pxf_m_parsefile),
    IOS("SetBase", pxf_m_setbase),
    IOS("GetBase", pxf_m_getbase),
    IOS("ExternalEntityParserCreate", pxf_m_ext_create),
    IOS("SetParamEntityParsing", pxf_m_set_param_ent),
    IOS("UseForeignDTD", pxf_m_use_foreign_dtd),
    IOS("GetInputContext", pxf_m_get_input_ctx),
    IOS("SetReparseDeferralEnabled", pxf_m_set_reparse),
    IOS("GetReparseDeferralEnabled", pxf_m_get_reparse),
    IOS("SetBillionLaughsAttackProtectionMaximumAmplification", pxf_m_set_blap_amp),
    IOS("SetBillionLaughsAttackProtectionActivationThreshold", pxf_m_set_blap_thr),
    IOS("SetAllocTrackerMaximumAmplification", pxf_m_set_at_amp),
    IOS("SetAllocTrackerActivationThreshold", pxf_m_set_at_thr),
};

static rt_class px_parser_class = {
    .name = "xmlparser",
    .slots = px_parser_slots,
    .nslots = (int32_t)(sizeof px_parser_slots / sizeof px_parser_slots[0]),
    .size = sizeof(px_parser_obj),
    .construct = px_parser_no_construct,
};

static void px_set_rw_prop(rt_class *cls, const char *name, rt_func *getter, rt_func *setter)
{
    rt_val p = rt_property_new(sys_func_val(getter), sys_func_val(setter), rt_val_none(), rt_val_none());
    ntab_put((ntab **)&cls->extra, rt_name_c(name), p);
    rt_mro_cache_invalidate();
}

static void px_init_classes(void)
{
    if (px_classes_ready) return;
    px_classes_ready = 1;
    rt_cls_enable();
    rt_class_init(&px_error_class);
    rt_class_init(&px_parser_class);
    ntab_put((ntab **)&px_error_class.extra, rt_name_c("__module__"), sys_cstr("xml.parsers.expat"));
    ntab_put((ntab **)&px_parser_class.extra, rt_name_c("__module__"), sys_cstr("pyexpat"));

    /* Read-write config properties */
    px_set_rw_prop(&px_parser_class, "buffer_text", &pxf_p_buftext_g, &pxf_p_buftext_s);
    px_set_rw_prop(&px_parser_class, "buffer_size", &pxf_p_bufsize_g, &pxf_p_bufsize_s);
    px_set_rw_prop(&px_parser_class, "ordered_attributes", &pxf_p_ord_g, &pxf_p_ord_s);
    px_set_rw_prop(&px_parser_class, "specified_attributes", &pxf_p_spec_g, &pxf_p_spec_s);
    px_set_rw_prop(&px_parser_class, "namespace_prefixes", &pxf_p_nspfx_g, &pxf_p_nspfx_s);

    /* Read-only state/position/error properties */
    io_set_prop(&px_parser_class, "buffer_used", &pxf_p_bufused_g);
    io_set_prop(&px_parser_class, "intern", &pxf_p_intern_g);
    io_set_prop(&px_parser_class, "CurrentLineNumber", &pxf_p_cur_line);
    io_set_prop(&px_parser_class, "CurrentColumnNumber", &pxf_p_cur_col);
    io_set_prop(&px_parser_class, "CurrentByteIndex", &pxf_p_cur_byte);
    io_set_prop(&px_parser_class, "ErrorCode", &pxf_p_err_code);
    io_set_prop(&px_parser_class, "ErrorLineNumber", &pxf_p_err_line);
    io_set_prop(&px_parser_class, "ErrorColumnNumber", &pxf_p_err_col);
    io_set_prop(&px_parser_class, "ErrorByteIndex", &pxf_p_err_byte);

    /* 22 handler properties */
    px_set_rw_prop(&px_parser_class, "StartElementHandler", &pxf_hg_start_el, &pxf_hs_start_el);
    px_set_rw_prop(&px_parser_class, "EndElementHandler", &pxf_hg_end_el, &pxf_hs_end_el);
    px_set_rw_prop(&px_parser_class, "ProcessingInstructionHandler", &pxf_hg_pi, &pxf_hs_pi);
    px_set_rw_prop(&px_parser_class, "CharacterDataHandler", &pxf_hg_char_data, &pxf_hs_char_data);
    px_set_rw_prop(&px_parser_class, "UnparsedEntityDeclHandler", &pxf_hg_unparsed_ent, &pxf_hs_unparsed_ent);
    px_set_rw_prop(&px_parser_class, "NotationDeclHandler", &pxf_hg_notation, &pxf_hs_notation);
    px_set_rw_prop(&px_parser_class, "StartNamespaceDeclHandler", &pxf_hg_start_ns, &pxf_hs_start_ns);
    px_set_rw_prop(&px_parser_class, "EndNamespaceDeclHandler", &pxf_hg_end_ns, &pxf_hs_end_ns);
    px_set_rw_prop(&px_parser_class, "CommentHandler", &pxf_hg_comment, &pxf_hs_comment);
    px_set_rw_prop(&px_parser_class, "StartCdataSectionHandler", &pxf_hg_start_cdata, &pxf_hs_start_cdata);
    px_set_rw_prop(&px_parser_class, "EndCdataSectionHandler", &pxf_hg_end_cdata, &pxf_hs_end_cdata);
    px_set_rw_prop(&px_parser_class, "DefaultHandler", &pxf_hg_def, &pxf_hs_def);
    px_set_rw_prop(&px_parser_class, "DefaultHandlerExpand", &pxf_hg_def_expand, &pxf_hs_def_expand);
    px_set_rw_prop(&px_parser_class, "NotStandaloneHandler", &pxf_hg_not_standalone, &pxf_hs_not_standalone);
    px_set_rw_prop(&px_parser_class, "ExternalEntityRefHandler", &pxf_hg_ext_ent_ref, &pxf_hs_ext_ent_ref);
    px_set_rw_prop(&px_parser_class, "StartDoctypeDeclHandler", &pxf_hg_start_doctype, &pxf_hs_start_doctype);
    px_set_rw_prop(&px_parser_class, "EndDoctypeDeclHandler", &pxf_hg_end_doctype, &pxf_hs_end_doctype);
    px_set_rw_prop(&px_parser_class, "EntityDeclHandler", &pxf_hg_entity_decl, &pxf_hs_entity_decl);
    px_set_rw_prop(&px_parser_class, "XmlDeclHandler", &pxf_hg_xml_decl, &pxf_hs_xml_decl);
    px_set_rw_prop(&px_parser_class, "ElementDeclHandler", &pxf_hg_element_decl, &pxf_hs_element_decl);
    px_set_rw_prop(&px_parser_class, "AttlistDeclHandler", &pxf_hg_attlist_decl, &pxf_hs_attlist_decl);
    px_set_rw_prop(&px_parser_class, "SkippedEntityHandler", &pxf_hg_skipped_ent, &pxf_hs_skipped_ent);
}

/* ---------- pyexpat.errors and pyexpat.model submodules ---------- */

static rt_val px_build_errors_mod(void)
{
    rt_val mv = rt_mod_register((rt_str){ "pyexpat.errors", 14 });
    rt_obj *em = rt_val_obj_ptr(mv);
    nm_set(em, "__doc__", sys_cstr("Constants used to describe error conditions."));
    rt_dict *codes = rt_dict_new();
    rt_dict *messages = rt_dict_new();

    static const struct {
        enum XML_Error code;
        const char *name;
    } err_tab[] = {
        { XML_ERROR_NO_MEMORY, "XML_ERROR_NO_MEMORY" },
        { XML_ERROR_SYNTAX, "XML_ERROR_SYNTAX" },
        { XML_ERROR_NO_ELEMENTS, "XML_ERROR_NO_ELEMENTS" },
        { XML_ERROR_INVALID_TOKEN, "XML_ERROR_INVALID_TOKEN" },
        { XML_ERROR_UNCLOSED_TOKEN, "XML_ERROR_UNCLOSED_TOKEN" },
        { XML_ERROR_PARTIAL_CHAR, "XML_ERROR_PARTIAL_CHAR" },
        { XML_ERROR_TAG_MISMATCH, "XML_ERROR_TAG_MISMATCH" },
        { XML_ERROR_DUPLICATE_ATTRIBUTE, "XML_ERROR_DUPLICATE_ATTRIBUTE" },
        { XML_ERROR_JUNK_AFTER_DOC_ELEMENT, "XML_ERROR_JUNK_AFTER_DOC_ELEMENT" },
        { XML_ERROR_PARAM_ENTITY_REF, "XML_ERROR_PARAM_ENTITY_REF" },
        { XML_ERROR_UNDEFINED_ENTITY, "XML_ERROR_UNDEFINED_ENTITY" },
        { XML_ERROR_RECURSIVE_ENTITY_REF, "XML_ERROR_RECURSIVE_ENTITY_REF" },
        { XML_ERROR_ASYNC_ENTITY, "XML_ERROR_ASYNC_ENTITY" },
        { XML_ERROR_BAD_CHAR_REF, "XML_ERROR_BAD_CHAR_REF" },
        { XML_ERROR_BINARY_ENTITY_REF, "XML_ERROR_BINARY_ENTITY_REF" },
        { XML_ERROR_ATTRIBUTE_EXTERNAL_ENTITY_REF, "XML_ERROR_ATTRIBUTE_EXTERNAL_ENTITY_REF" },
        { XML_ERROR_MISPLACED_XML_PI, "XML_ERROR_MISPLACED_XML_PI" },
        { XML_ERROR_UNKNOWN_ENCODING, "XML_ERROR_UNKNOWN_ENCODING" },
        { XML_ERROR_INCORRECT_ENCODING, "XML_ERROR_INCORRECT_ENCODING" },
        { XML_ERROR_UNCLOSED_CDATA_SECTION, "XML_ERROR_UNCLOSED_CDATA_SECTION" },
        { XML_ERROR_EXTERNAL_ENTITY_HANDLING, "XML_ERROR_EXTERNAL_ENTITY_HANDLING" },
        { XML_ERROR_NOT_STANDALONE, "XML_ERROR_NOT_STANDALONE" },
        { XML_ERROR_UNEXPECTED_STATE, "XML_ERROR_UNEXPECTED_STATE" },
        { XML_ERROR_ENTITY_DECLARED_IN_PE, "XML_ERROR_ENTITY_DECLARED_IN_PE" },
        { XML_ERROR_FEATURE_REQUIRES_XML_DTD, "XML_ERROR_FEATURE_REQUIRES_XML_DTD" },
        { XML_ERROR_CANT_CHANGE_FEATURE_ONCE_PARSING, "XML_ERROR_CANT_CHANGE_FEATURE_ONCE_PARSING" },
        { XML_ERROR_UNBOUND_PREFIX, "XML_ERROR_UNBOUND_PREFIX" },
        { XML_ERROR_UNDECLARING_PREFIX, "XML_ERROR_UNDECLARING_PREFIX" },
        { XML_ERROR_INCOMPLETE_PE, "XML_ERROR_INCOMPLETE_PE" },
        { XML_ERROR_XML_DECL, "XML_ERROR_XML_DECL" },
        { XML_ERROR_TEXT_DECL, "XML_ERROR_TEXT_DECL" },
        { XML_ERROR_PUBLICID, "XML_ERROR_PUBLICID" },
        { XML_ERROR_SUSPENDED, "XML_ERROR_SUSPENDED" },
        { XML_ERROR_NOT_SUSPENDED, "XML_ERROR_NOT_SUSPENDED" },
        { XML_ERROR_ABORTED, "XML_ERROR_ABORTED" },
        { XML_ERROR_FINISHED, "XML_ERROR_FINISHED" },
        { XML_ERROR_SUSPEND_PE, "XML_ERROR_SUSPEND_PE" },
        { XML_ERROR_RESERVED_PREFIX_XML, "XML_ERROR_RESERVED_PREFIX_XML" },
        { XML_ERROR_RESERVED_PREFIX_XMLNS, "XML_ERROR_RESERVED_PREFIX_XMLNS" },
        { XML_ERROR_RESERVED_NAMESPACE_URI, "XML_ERROR_RESERVED_NAMESPACE_URI" },
        { XML_ERROR_INVALID_ARGUMENT, "XML_ERROR_INVALID_ARGUMENT" },
#if PX_EXPAT_VER >= 20201
        { XML_ERROR_NO_BUFFER, "XML_ERROR_NO_BUFFER" },
#endif
#if PX_EXPAT_VER >= 20400
        { XML_ERROR_AMPLIFICATION_LIMIT_BREACH, "XML_ERROR_AMPLIFICATION_LIMIT_BREACH" },
#endif
#if PX_EXPAT_VER >= 20600
        { XML_ERROR_NOT_STARTED, "XML_ERROR_NOT_STARTED" },
#endif
    };

    size_t nerr = sizeof err_tab / sizeof err_tab[0];
    for (size_t i = 0; i < nerr; i++) {
        const char *msg = XML_ErrorString(err_tab[i].code);
        if (msg) {
            rt_val ms = sys_cstr(msg);
            rt_val ci = rt_val_int((rt_int)err_tab[i].code);
            nm_set(em, err_tab[i].name, ms);
            rt_dict_set(codes, ms, ci);
            rt_dict_set(messages, ci, ms);
        }
    }
    nm_set(em, "codes", rt_val_dict(codes));
    nm_set(em, "messages", rt_val_dict(messages));
    return mv;
}

static rt_val px_build_model_mod(void)
{
    rt_val mv = rt_mod_register((rt_str){ "pyexpat.model", 13 });
    rt_obj *mm = rt_val_obj_ptr(mv);
    nm_set(mm, "__doc__", sys_cstr("Constants used to interpret content model information."));
    nm_set(mm, "XML_CTYPE_EMPTY", rt_val_int((rt_int)XML_CTYPE_EMPTY));
    nm_set(mm, "XML_CTYPE_ANY", rt_val_int((rt_int)XML_CTYPE_ANY));
    nm_set(mm, "XML_CTYPE_MIXED", rt_val_int((rt_int)XML_CTYPE_MIXED));
    nm_set(mm, "XML_CTYPE_NAME", rt_val_int((rt_int)XML_CTYPE_NAME));
    nm_set(mm, "XML_CTYPE_CHOICE", rt_val_int((rt_int)XML_CTYPE_CHOICE));
    nm_set(mm, "XML_CTYPE_SEQ", rt_val_int((rt_int)XML_CTYPE_SEQ));
    nm_set(mm, "XML_CQUANT_NONE", rt_val_int((rt_int)XML_CQUANT_NONE));
    nm_set(mm, "XML_CQUANT_OPT", rt_val_int((rt_int)XML_CQUANT_OPT));
    nm_set(mm, "XML_CQUANT_REP", rt_val_int((rt_int)XML_CQUANT_REP));
    nm_set(mm, "XML_CQUANT_PLUS", rt_val_int((rt_int)XML_CQUANT_PLUS));
    return mv;
}

/* ---------- module builder ---------- */

static void nm_build_pyexpat(rt_obj *m)
{
    px_init_classes();
    nm_set(m, "__doc__", sys_cstr("Python wrapper for Expat parser."));
    nm_set(m, "ParserCreate", sys_func_val(&pxf_parser_create));
    nm_set(m, "ErrorString", sys_func_val(&pxf_error_string));
    nm_set(m, "ExpatError", rt_val_class(&px_error_class));
    nm_set(m, "error", rt_val_class(&px_error_class));
    nm_set(m, "XMLParserType", rt_val_class(&px_parser_class));

    nm_set(m, "EXPAT_VERSION", sys_cstr(XML_ExpatVersion()));
    XML_Expat_Version ver = XML_ExpatVersionInfo();
    rt_val vitems[3] = {
        rt_val_int((rt_int)ver.major),
        rt_val_int((rt_int)ver.minor),
        rt_val_int((rt_int)ver.micro),
    };
    nm_set(m, "version_info", rt_val_tuple(rt_tuple_from(3, vitems)));
    nm_set(m, "native_encoding", sys_cstr("UTF-8"));

    rt_list *feats = rt_list_new();
    const XML_Feature *fl = XML_GetFeatureList();
    if (fl) {
        for (; fl->feature != XML_FEATURE_END; fl++) {
            rt_val pair[2] = { sys_cstr(fl->name), rt_val_int((rt_int)fl->value) };
            rt_list_append(feats, rt_val_tuple(rt_tuple_from(2, pair)));
        }
    }
    nm_set(m, "features", rt_val_list(feats));

    nm_set(m, "XML_PARAM_ENTITY_PARSING_NEVER", rt_val_int((rt_int)XML_PARAM_ENTITY_PARSING_NEVER));
    nm_set(m, "XML_PARAM_ENTITY_PARSING_UNLESS_STANDALONE", rt_val_int((rt_int)XML_PARAM_ENTITY_PARSING_UNLESS_STANDALONE));
    nm_set(m, "XML_PARAM_ENTITY_PARSING_ALWAYS", rt_val_int((rt_int)XML_PARAM_ENTITY_PARSING_ALWAYS));

    nm_set(m, "errors", px_build_errors_mod());
    nm_set(m, "model", px_build_model_mod());
}

void rt_reg_mod_pyexpat(void) { rt_native_register("pyexpat", nm_build_pyexpat); }
