/* canopy runtime: native core `_ctypes` (CPython 3.15.3 Modules/_ctypes, on-demand libffi).
 * Included by rt_core_ctypes.c (and rt.c amalgamation). Decoupled via rt_reg_mod__ctypes() so
 * programs that never import _ctypes or ctypes link zero bytes of this translation unit.
 * Supports C scalar data types (_SimpleCData), sizeof, alignment, Structure, Union, Array, _Pointer,
 * CField, byref, addressof, resize, cast, memmove, memset, string_at, wstring_at, memoryview_at,
 * from_buffer, from_buffer_copy, from_address, big/little-endian byte swapping, dynamic CDLL/dlopen/
 * dlsym/dlclose/in_dll, libffi foreign calls (scalars, pointers, structs, varargs, use_errno, errcheck),
 * and CFUNCTYPE Python-to-C callback closures via ffi_closure_alloc / ffi_prep_closure_loc.
 * Plain ISO C11 only: zero compiler extensions, warning-free under -std=c11 -pedantic-errors -Wall -Wextra -Werror. */

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <wchar.h>
#if defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#if defined(__APPLE__)
#define CT_RTLD_LOCAL  4
#define CT_RTLD_GLOBAL 8
#else
#define CT_RTLD_LOCAL  0
#define CT_RTLD_GLOBAL 256
#endif

#define CT_FUNCFLAG_CDECL         1
#define CT_FUNCFLAG_PYTHONAPI     4
#define CT_FUNCFLAG_USE_ERRNO     8
#define CT_FUNCFLAG_USE_LASTERROR 16
#define CT_MAX_ARGCOUNT           1024

/* Unique, valid ISO C11 sentinel addresses for Lib/ctypes/__init__.py's built-in CFUNCTYPE/PYFUNCTYPE wrappers. */
static int ct_sentinel_memmove;
static int ct_sentinel_memset;
static int ct_sentinel_string_at;
static int ct_sentinel_cast;
static int ct_sentinel_memoryview_at;
static int ct_sentinel_wstring_at;

typedef enum ct_kind {
    CT_KIND_NONE = 0,
    CT_KIND_SIMPLE,
    CT_KIND_STRUCT,
    CT_KIND_UNION,
    CT_KIND_ARRAY,
    CT_KIND_POINTER,
    CT_KIND_FUNCPTR
} ct_kind;

typedef struct ct_field_info {
    const rt_name *name;
    rt_class *ctype;
    int64_t offset;
    int64_t size;
    int32_t bit_offset;
    int32_t bit_size;
    int32_t is_bitfield;
    int32_t is_anonymous;
} ct_field_info;

typedef struct ct_stginfo {
    ct_kind kind;
    int64_t size;
    int64_t align;
    int64_t length;
    char typecode[4];
    int swapped;
    int finalized;
    int pack;
    int direct_simple;
    rt_class *proto;
    rt_class *swapped_cls;
    rt_class *ptr_cls;
    ct_field_info *fields;
    int64_t nfields;
    rt_val restype;
    rt_val argtypes;
    int64_t flags;
    ffi_type *ffi_t;
} ct_stginfo;

typedef struct rt_cdata {
    rt_obj hdr;
    unsigned char *b_ptr;
    int64_t b_size;
    int64_t b_length;
    int b_needsfree;
    rt_val b_base;
    rt_val b_objects;
    uintptr_t fn_addr;
    rt_val fn_callable;
    rt_val fn_restype;
    rt_val fn_argtypes;
    rt_val fn_errcheck;
} rt_cdata;

typedef struct rt_carg {
    rt_obj hdr;
    rt_val obj;
    unsigned char *ptr;
    int64_t offset;
} rt_carg;

typedef struct rt_cfield {
    rt_obj hdr;
    const rt_name *name;
    rt_class *ctype;
    int64_t offset;
    int64_t size;
    int64_t byte_size;
    int32_t bit_offset;
    int32_t bit_size;
    int32_t is_bitfield;
    int32_t is_anonymous;
    int32_t swapped;
} rt_cfield;

typedef struct rt_ct_arr_iter {
    rt_obj hdr;
    rt_val arr;
    int64_t idx;
    int64_t len;
} rt_ct_arr_iter;

typedef struct ct_pyobj_box {
    rt_val val;
} ct_pyobj_box;

typedef struct ct_stg_entry {
    rt_class *cls;
    ct_stginfo *stg;
} ct_stg_entry;

typedef struct ct_arr_cache_ent {
    rt_class *elem;
    int64_t len;
    rt_class *arr_cls;
} ct_arr_cache_ent;

typedef struct ct_closure_rec {
    ffi_closure *closure;
    void *code_ptr;
    ffi_cif cif;
    ffi_type **arg_ffis;
    ffi_type *ret_ffi;
    rt_class **arg_classes;
    rt_class *ret_class;
    int nargs;
    int flags;
    rt_val callable;
    rt_val restype;
} ct_closure_rec;

/* Global GC-rooted state */
static ct_stg_entry *ct_stg_tab;
static size_t ct_stg_cap;
static size_t ct_stg_len;

static ct_arr_cache_ent *ct_arr_cache;
static size_t ct_arr_cap;
static size_t ct_arr_len;

static ct_closure_rec **ct_closures;
static size_t ct_closures_cap;
static size_t ct_closures_len;

static rt_rlock ct_lock = RT_RLOCK_INIT;

static int ct_errno_val;
static int ct_roots_ready;
static int ct_classes_ready;

/* Classes & metaclasses */
static rt_class ct_meta_simple;
static rt_class ct_meta_struct;
static rt_class ct_meta_union;
static rt_class ct_meta_array;
static rt_class ct_meta_pointer;
static rt_class ct_meta_funcptr;

static rt_class ct_cdata_class;
static rt_class ct_simple_class;
static rt_class ct_struct_class;
static rt_class ct_union_class;
static rt_class ct_array_class;
static rt_class ct_pointer_class;
static rt_class ct_funcptr_class;
static rt_class ct_cfield_class;
static rt_class ct_carg_class;
static rt_class ct_arr_iter_class;
static rt_class ct_arg_error_class;

static void ct_init_classes(void);
static rt_val ct_make_array_type(rt_class *elem_cls, int64_t length);
static rt_val ct_read_cdata_val(rt_class *cls, unsigned char *ptr, rt_val base, int unwrap_simple);
static void ct_write_cdata_val(rt_class *cls, unsigned char *ptr, rt_val owner, rt_val val);
static void ct_struct_set_fields(rt_class *cls, ct_stginfo *stg, rt_val fields_val, int is_union);

static int ct_host_little_endian(void)
{
    uint16_t u = 1;
    unsigned char b[2];
    memcpy(b, &u, 2);
    return b[0] == 1;
}

static void ct_ensure_roots(void)
{
    if (ct_roots_ready) return;
    ct_roots_ready = 1;
    rt_gc_add_root(&ct_stg_tab, sizeof ct_stg_tab);
    rt_gc_add_root(&ct_arr_cache, sizeof ct_arr_cache);
    rt_gc_add_root(&ct_closures, sizeof ct_closures);
}

/* ---------- StgInfo hash table (rt_class* -> ct_stginfo*) ---------- */

static size_t ct_ptr_hash(const void *p)
{
    uintptr_t u = (uintptr_t)p;
    u ^= u >> 16;
    u *= (uintptr_t)UINT64_C(0x45d9f3b);
    u ^= u >> 16;
    return (size_t)u;
}

static void ct_stg_grow(size_t ncap)
{
    ct_stg_entry *nt = rt_alloc(ncap * sizeof *nt);
    memset(nt, 0, ncap * sizeof *nt);
    if (ct_stg_tab) {
        for (size_t i = 0; i < ct_stg_cap; i++) {
            if (!ct_stg_tab[i].cls) continue;
            size_t h = ct_ptr_hash(ct_stg_tab[i].cls) & (ncap - 1u);
            while (nt[h].cls) h = (h + 1u) & (ncap - 1u);
            nt[h] = ct_stg_tab[i];
        }
    }
    ct_stg_tab = nt;
    ct_stg_cap = ncap;
}

static void ct_stg_put(rt_class *cls, ct_stginfo *stg)
{
    ct_ensure_roots();
    rt_lock_acquire(&ct_lock);
    if (ct_stg_cap == 0) ct_stg_grow(64u);
    else if ((ct_stg_len + 1u) * 2u > ct_stg_cap) ct_stg_grow(ct_stg_cap * 2u);
    size_t h = ct_ptr_hash(cls) & (ct_stg_cap - 1u);
    while (ct_stg_tab[h].cls && ct_stg_tab[h].cls != cls) h = (h + 1u) & (ct_stg_cap - 1u);
    if (!ct_stg_tab[h].cls) ct_stg_len++;
    ct_stg_tab[h].cls = cls;
    ct_stg_tab[h].stg = stg;
    rt_lock_release(&ct_lock);
}

static ct_stginfo *ct_stg_get_exact(rt_class *cls)
{
    if (!cls || !ct_stg_tab || ct_stg_cap == 0) return NULL;
    size_t h = ct_ptr_hash(cls) & (ct_stg_cap - 1u);
    while (ct_stg_tab[h].cls) {
        if (ct_stg_tab[h].cls == cls) return ct_stg_tab[h].stg;
        h = (h + 1u) & (ct_stg_cap - 1u);
    }
    return NULL;
}

static ct_stginfo *ct_stg_of(rt_class *cls)
{
    if (!cls) return NULL;
    ct_stginfo *s = ct_stg_get_exact(cls);
    if (s) return s;
    class_ready(cls);
    for (int32_t i = 0; i < cls->nmro; i++) {
        s = ct_stg_get_exact(cls->mro[i]);
        if (s) return s;
    }
    return NULL;
}

static ct_stginfo *ct_stg_alloc(ct_kind kind)
{
    ct_stginfo *s = rt_alloc(sizeof *s);
    memset(s, 0, sizeof *s);
    s->kind = kind;
    s->align = 1;
    s->restype = rt_val_none();
    s->argtypes = rt_val_none();
    return s;
}

/* ---------- Numeric / UTF-8 / wchar helpers ---------- */

static rt_val ct_u64_val(uint64_t u)
{
    if (u <= (uint64_t)INT64_MAX) return rt_val_int((int64_t)u);
    uint32_t d[2];
    d[0] = (uint32_t)(u & UINT64_C(0xFFFFFFFF));
    d[1] = (uint32_t)(u >> 32);
    return big_from_mag(d, 2, 0);
}

static rt_val ct_index_unwrap(rt_val v)
{
    if (rt_val_is_int(v) || rt_val_is_bool(v) || rt_val_is_big(v)) return v;
    if (rt_val_is_obj(v)) {
        rt_val r;
        if (rt_obj_special(v, "__index__", NULL, 0, &r)) {
            if (rt_val_is_int(r) || rt_val_is_bool(r) || rt_val_is_big(r)) return r;
            rt_fail_fmt("TypeError", "__index__ returned non-int (type %s)", tag_name(r));
        }
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

static uint64_t ct_to_u64_wrap(rt_val v)
{
    rt_val iv = ct_index_unwrap(v);
    if (rt_val_is_int(iv)) return (uint64_t)rt_val_i48(iv);
    if (rt_val_is_bool(iv)) return (uint64_t)(rt_val_bval(iv) ? 1 : 0);
    const rt_big *bg = rt_val_big_ptr(iv);
    uint64_t mag = (uint64_t)bg->d[0];
    if (bg->n > 1) mag |= ((uint64_t)bg->d[1] << 32);
    return bg->neg ? (UINT64_C(0) - mag) : mag;
}

static int64_t ct_to_i64(rt_val v)
{
    rt_val iv = ct_index_unwrap(v);
    rt_int out;
    if (rt_big_to_i64(iv, &out)) return out;
    rt_fail("OverflowError", "Python int too large to convert to C long");
}

static uint64_t ct_to_u64_strict(rt_val v)
{
    rt_val iv = ct_index_unwrap(v);
    if (rt_val_is_bool(iv)) return rt_val_bval(iv) ? 1u : 0u;
    if (rt_val_is_int(iv)) {
        if (rt_val_i48(iv) < 0) rt_fail("OverflowError", "can't convert negative int to unsigned");
        return (uint64_t)rt_val_i48(iv);
    }
    const rt_big *bg = rt_val_big_ptr(iv);
    if (bg->neg || bg->n > 2) rt_fail("OverflowError", "int too large to convert to C unsigned long");
    uint64_t mag = (uint64_t)bg->d[0];
    if (bg->n > 1) mag |= ((uint64_t)bg->d[1] << 32);
    return mag;
}

static double ct_to_double(rt_val v)
{
    if (rt_val_is_float(v)) return rt_val_flt(v);
    if (rt_val_is_int(v)) return (double)rt_val_i48(v);
    if (rt_val_is_bool(v)) return rt_val_bval(v) ? 1.0 : 0.0;
    if (rt_val_is_big(v)) return rt_big_to_double(v);
    if (rt_val_is_obj(v)) {
        rt_val r;
        if (rt_obj_special(v, "__float__", NULL, 0, &r) && rt_val_is_float(r)) return rt_val_flt(r);
        if (rt_obj_special(v, "__index__", NULL, 0, &r)) return ct_to_double(r);
    }
    rt_fail_fmt("TypeError", "must be real number, not %s", tag_name(v));
}

static void ct_to_complex(rt_val v, double *re, double *im)
{
    if (rt_val_is_complex(v)) {
        *re = rt_val_complex_ptr(v)->re;
        *im = rt_val_complex_ptr(v)->im;
        return;
    }
    if (rt_val_is_float(v) || rt_val_is_int(v) || rt_val_is_bool(v) || rt_val_is_big(v)) {
        *re = ct_to_double(v);
        *im = 0.0;
        return;
    }
    if (rt_val_is_obj(v)) {
        rt_val r;
        if (rt_obj_special(v, "__complex__", NULL, 0, &r) && rt_val_is_complex(r)) {
            *re = rt_val_complex_ptr(r)->re;
            *im = rt_val_complex_ptr(r)->im;
            return;
        }
        *re = ct_to_double(v);
        *im = 0.0;
        return;
    }
    rt_fail_fmt("TypeError", "must be real number or complex, not %s", tag_name(v));
}

static void ct_bswap(unsigned char *buf, size_t n)
{
    for (size_t i = 0; i < n / 2u; i++) {
        unsigned char t = buf[i];
        buf[i] = buf[n - 1u - i];
        buf[n - 1u - i] = t;
    }
}

static rt_str ct_wchars_to_str(const wchar_t *wp, int64_t n)
{
    size_t mark = g_sb.len;
    for (int64_t i = 0; i < n; i++) {
        uint32_t cp = (uint32_t)wp[i];
        if (sizeof(wchar_t) == 2 && cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < n) {
            uint32_t lo = (uint32_t)wp[i + 1];
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                i++;
            }
        }
        sb_cp(cp);
    }
    return sb_take(mark);
}

static int64_t ct_str_to_wchars(rt_str s, wchar_t *out, int64_t cap)
{
    int64_t count = 0;
    int64_t pos = 0;
    while (pos < s.len) {
        int step = 0;
        uint32_t cp = u8_decode((const unsigned char *)s.p + pos, &step);
        if (step <= 0) step = 1;
        pos += step;
        if (sizeof(wchar_t) == 2 && cp > 0xFFFFu) {
            if (out && count + 2 <= cap) {
                uint32_t v = cp - 0x10000u;
                out[count] = (wchar_t)(0xD800u + (v >> 10));
                out[count + 1] = (wchar_t)(0xDC00u + (v & 0x3FFu));
            }
            count += 2;
        } else {
            if (out && count < cap) out[count] = (wchar_t)cp;
            count++;
        }
    }
    return count;
}

/* ---------- CData allocation & buffer hook ---------- */

static int ct_is_cdata_obj(rt_val v)
{
    return rt_val_is_obj(v) && rt_class_is_subclass(rt_val_obj_ptr(v)->cls, &ct_cdata_class);
}

static bool ct_buf_hook_impl(rt_val v, unsigned char **p, int64_t *len, int *ro)
{
    if (!ct_is_cdata_obj(v)) return false;
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(v);
    *p = cd->b_ptr;
    *len = cd->b_size;
    *ro = 0;
    return true;
}

static rt_cdata *ct_cdata_alloc(rt_class *cls, unsigned char *ext_ptr, int64_t size, rt_val base)
{
    ct_stginfo *stg = ct_stg_of(cls);
    if (size < 0) size = stg ? stg->size : 0;
    rt_cdata *cd = (rt_cdata *)rt_obj_new(cls, sizeof(rt_cdata));
    if (ext_ptr) {
        cd->b_ptr = ext_ptr;
        cd->b_needsfree = 0;
        cd->b_base = base;
    } else {
        size_t alloc_sz = size > 0 ? (size_t)size : 1u;
        cd->b_ptr = rt_alloc(alloc_sz);
        memset(cd->b_ptr, 0, alloc_sz);
        cd->b_needsfree = 1;
        cd->b_base = rt_val_none();
    }
    cd->b_size = size;
    cd->b_length = stg ? stg->length : 0;
    cd->b_objects = rt_val_none();
    cd->fn_addr = 0;
    cd->fn_callable = rt_val_none();
    cd->fn_restype = rt_val_dummy();
    cd->fn_argtypes = rt_val_dummy();
    cd->fn_errcheck = rt_val_none();
    return cd;
}

static void ct_keep_ref(rt_val owner, rt_val ref)
{
    if (!ct_is_cdata_obj(owner)) return;
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(owner);
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    if (stg && stg->kind == CT_KIND_SIMPLE) {
        cd->b_objects = ref;
        return;
    }
    if (!rt_val_is_dict(cd->b_objects)) {
        rt_dict *d = rt_dict_new();
        if (!rt_val_is_none(cd->b_objects)) rt_dict_set(d, rt_val_int(0), cd->b_objects);
        cd->b_objects = rt_val_dict(d);
    }
    rt_dict_set(rt_val_dict_ptr(cd->b_objects), rt_val_int(rt_val_dict_ptr(cd->b_objects)->len), ref);
}

/* ---------- Simple scalar type table ---------- */

static int ct_simple_type_info(const char *tc, int64_t *sz_out, int64_t *al_out, int *swappable_out)
{
    int64_t sz = 0, al = 1;
    int sw = 0;
    if (tc[0] == '\0') return 0;
    if (tc[1] == '\0') {
        switch (tc[0]) {
        case '?': sz = (int64_t)sizeof(_Bool); al = (int64_t)_Alignof(_Bool); sw = 1; break;
        case 'c': sz = 1; al = 1; sw = 1; break;
        case 'b': sz = (int64_t)sizeof(signed char); al = (int64_t)_Alignof(signed char); sw = 1; break;
        case 'B': sz = (int64_t)sizeof(unsigned char); al = (int64_t)_Alignof(unsigned char); sw = 1; break;
        case 'u': sz = (int64_t)sizeof(wchar_t); al = (int64_t)_Alignof(wchar_t); sw = 1; break;
        case 'h': sz = (int64_t)sizeof(short); al = (int64_t)_Alignof(short); sw = 1; break;
        case 'H': sz = (int64_t)sizeof(unsigned short); al = (int64_t)_Alignof(unsigned short); sw = 1; break;
        case 'i': sz = (int64_t)sizeof(int); al = (int64_t)_Alignof(int); sw = 1; break;
        case 'I': sz = (int64_t)sizeof(unsigned int); al = (int64_t)_Alignof(unsigned int); sw = 1; break;
        case 'l': sz = (int64_t)sizeof(long); al = (int64_t)_Alignof(long); sw = 1; break;
        case 'L': sz = (int64_t)sizeof(unsigned long); al = (int64_t)_Alignof(unsigned long); sw = 1; break;
        case 'q': sz = (int64_t)sizeof(long long); al = (int64_t)_Alignof(long long); sw = 1; break;
        case 'Q': sz = (int64_t)sizeof(unsigned long long); al = (int64_t)_Alignof(unsigned long long); sw = 1; break;
        case 'f': sz = (int64_t)sizeof(float); al = (int64_t)_Alignof(float); sw = 1; break;
        case 'd': sz = (int64_t)sizeof(double); al = (int64_t)_Alignof(double); sw = 1; break;
        case 'g': sz = (int64_t)sizeof(long double); al = (int64_t)_Alignof(long double); sw = 1; break;
        case 'z': sz = (int64_t)sizeof(char *); al = (int64_t)_Alignof(char *); sw = 0; break;
        case 'Z': sz = (int64_t)sizeof(wchar_t *); al = (int64_t)_Alignof(wchar_t *); sw = 0; break;
        case 'P': sz = (int64_t)sizeof(void *); al = (int64_t)_Alignof(void *); sw = 0; break;
        case 'O': sz = (int64_t)sizeof(void *); al = (int64_t)_Alignof(void *); sw = 0; break;
        default: return 0;
        }
    } else if (tc[0] == 'Z' && tc[2] == '\0') {
        switch (tc[1]) {
        case 'f': sz = (int64_t)(2u * sizeof(float)); al = (int64_t)_Alignof(float); sw = 1; break;
        case 'd': sz = (int64_t)(2u * sizeof(double)); al = (int64_t)_Alignof(double); sw = 1; break;
        case 'g': sz = (int64_t)(2u * sizeof(long double)); al = (int64_t)_Alignof(long double); sw = 1; break;
        default: return 0;
        }
    } else {
        return 0;
    }
    *sz_out = sz;
    *al_out = al;
    if (swappable_out) *swappable_out = sw;
    return 1;
}

static int ct_is_integer_code(const char *tc)
{
    if (tc[1] != '\0') return 0;
    switch (tc[0]) {
    case '?': case 'b': case 'B': case 'h': case 'H': case 'i': case 'I':
    case 'l': case 'L': case 'q': case 'Q':
        return 1;
    default:
        return 0;
    }
}

static int ct_is_signed_code(const char *tc)
{
    if (tc[1] != '\0') return 0;
    switch (tc[0]) {
    case 'b': case 'h': case 'i': case 'l': case 'q': return 1;
    default: return 0;
    }
}

/* ---------- Simple scalar read/write ---------- */

static rt_val ct_simple_read(const ct_stginfo *stg, const unsigned char *ptr)
{
    unsigned char tmp[64];
    size_t sz = (size_t)stg->size;
    if (sz > sizeof tmp) rt_fail("SystemError", "ctypes scalar size exceeds buffer");
    memcpy(tmp, ptr, sz);
    if (stg->swapped && sz > 1u) {
        if (stg->typecode[0] == 'Z' && stg->typecode[1] != '\0') {
            ct_bswap(tmp, sz / 2u);
            ct_bswap(tmp + sz / 2u, sz / 2u);
        } else {
            ct_bswap(tmp, sz);
        }
    }
    if (stg->typecode[1] == '\0') {
        switch (stg->typecode[0]) {
        case '?': { _Bool v; memcpy(&v, tmp, sizeof v); return rt_val_bool(v != 0); }
        case 'c': return rt_bytes_from(tmp, 1);
        case 'u': { wchar_t w; memcpy(&w, tmp, sizeof w); return rt_val_str(ct_wchars_to_str(&w, 1)); }
        case 'b': { signed char v; memcpy(&v, tmp, sizeof v); return rt_val_int((int64_t)v); }
        case 'B': { unsigned char v; memcpy(&v, tmp, sizeof v); return rt_val_int((int64_t)v); }
        case 'h': { short v; memcpy(&v, tmp, sizeof v); return rt_val_int((int64_t)v); }
        case 'H': { unsigned short v; memcpy(&v, tmp, sizeof v); return rt_val_int((int64_t)v); }
        case 'i': { int v; memcpy(&v, tmp, sizeof v); return rt_val_int((int64_t)v); }
        case 'I': { unsigned int v; memcpy(&v, tmp, sizeof v); return ct_u64_val((uint64_t)v); }
        case 'l': { long v; memcpy(&v, tmp, sizeof v); return rt_val_int((int64_t)v); }
        case 'L': { unsigned long v; memcpy(&v, tmp, sizeof v); return ct_u64_val((uint64_t)v); }
        case 'q': { long long v; memcpy(&v, tmp, sizeof v); return rt_val_int((int64_t)v); }
        case 'Q': { unsigned long long v; memcpy(&v, tmp, sizeof v); return ct_u64_val((uint64_t)v); }
        case 'f': { float v; memcpy(&v, tmp, sizeof v); return rt_val_float((double)v); }
        case 'd': { double v; memcpy(&v, tmp, sizeof v); return rt_val_float(v); }
        case 'g': { long double v; memcpy(&v, tmp, sizeof v); return rt_val_float((double)v); }
        case 'z': {
            const char *s = NULL;
            memcpy(&s, tmp, sizeof s);
            if (!s) return rt_val_none();
            return rt_bytes_from(s, (int64_t)strlen(s));
        }
        case 'Z': {
            const wchar_t *ws = NULL;
            memcpy(&ws, tmp, sizeof ws);
            if (!ws) return rt_val_none();
            int64_t n = 0;
            while (ws[n] != (wchar_t)0) n++;
            return rt_val_str(ct_wchars_to_str(ws, n));
        }
        case 'P': {
            uintptr_t u = 0;
            memcpy(&u, tmp, sizeof u);
            if (u == 0) return rt_val_none();
            return ct_u64_val((uint64_t)u);
        }
        case 'O': {
            ct_pyobj_box *box = NULL;
            memcpy(&box, tmp, sizeof box);
            if (!box) rt_fail("ValueError", "PyObject is NULL");
            return box->val;
        }
        default: break;
        }
    } else if (stg->typecode[0] == 'Z') {
        if (stg->typecode[1] == 'f') {
            float r, im;
            memcpy(&r, tmp, sizeof r);
            memcpy(&im, tmp + sizeof r, sizeof im);
            return rt_val_complex((double)r, (double)im);
        }
        if (stg->typecode[1] == 'd') {
            double r, im;
            memcpy(&r, tmp, sizeof r);
            memcpy(&im, tmp + sizeof r, sizeof im);
            return rt_val_complex(r, im);
        }
        if (stg->typecode[1] == 'g') {
            long double r, im;
            memcpy(&r, tmp, sizeof r);
            memcpy(&im, tmp + sizeof r, sizeof im);
            return rt_val_complex((double)r, (double)im);
        }
    }
    rt_fail("SystemError", "unsupported ctypes scalar typecode");
}

static void ct_simple_write(const ct_stginfo *stg, unsigned char *ptr, rt_val owner, rt_val val)
{
    unsigned char tmp[64];
    size_t sz = (size_t)stg->size;
    if (sz > sizeof tmp) rt_fail("SystemError", "ctypes scalar size exceeds buffer");
    memset(tmp, 0, sz);

    if (stg->typecode[1] == '\0') {
        switch (stg->typecode[0]) {
        case '?': { _Bool v = rt_val_truthy(val) ? 1 : 0; memcpy(tmp, &v, sizeof v); break; }
        case 'c': {
            if (rt_val_is_bytes(val) || rt_val_is_bytearray(val)) {
                if (rt_val_bytes_ptr(val)->len != 1) rt_fail("TypeError", "one character bytes, bytearray or integer expected");
                tmp[0] = rt_val_bytes_ptr(val)->p[0];
            } else if (rt_val_is_int(val) || rt_val_is_bool(val) || rt_val_is_big(val)) {
                int64_t iv = ct_to_i64(val);
                if (iv < 0 || iv > 255) rt_fail("OverflowError", "character integer out of range(0, 256)");
                tmp[0] = (unsigned char)iv;
            } else {
                rt_fail_fmt("TypeError", "one character bytes, bytearray or integer expected, got %s", tag_name(val));
            }
            break;
        }
        case 'u': {
            if (!rt_val_is_str(val)) rt_fail_fmt("TypeError", "one character unicode string expected, got %s", tag_name(val));
            wchar_t wb[2];
            int64_t cnt = ct_str_to_wchars(*rt_val_str_ptr(val), wb, 2);
            if (cnt != 1) rt_fail("TypeError", "one character unicode string expected");
            memcpy(tmp, &wb[0], sizeof(wchar_t));
            break;
        }
        case 'b': { unsigned char u = (unsigned char)ct_to_u64_wrap(val); memcpy(tmp, &u, sizeof u); break; }
        case 'B': { unsigned char u = (unsigned char)ct_to_u64_wrap(val); memcpy(tmp, &u, sizeof u); break; }
        case 'h': { unsigned short u = (unsigned short)ct_to_u64_wrap(val); memcpy(tmp, &u, sizeof u); break; }
        case 'H': { unsigned short u = (unsigned short)ct_to_u64_wrap(val); memcpy(tmp, &u, sizeof u); break; }
        case 'i': { unsigned int u = (unsigned int)ct_to_u64_wrap(val); memcpy(tmp, &u, sizeof u); break; }
        case 'I': { unsigned int u = (unsigned int)ct_to_u64_wrap(val); memcpy(tmp, &u, sizeof u); break; }
        case 'l': { unsigned long u = (unsigned long)ct_to_u64_wrap(val); memcpy(tmp, &u, sizeof u); break; }
        case 'L': { unsigned long u = (unsigned long)ct_to_u64_wrap(val); memcpy(tmp, &u, sizeof u); break; }
        case 'q': { unsigned long long u = (unsigned long long)ct_to_u64_wrap(val); memcpy(tmp, &u, sizeof u); break; }
        case 'Q': { unsigned long long u = (unsigned long long)ct_to_u64_wrap(val); memcpy(tmp, &u, sizeof u); break; }
        case 'f': { float v = (float)ct_to_double(val); memcpy(tmp, &v, sizeof v); break; }
        case 'd': { double v = ct_to_double(val); memcpy(tmp, &v, sizeof v); break; }
        case 'g': { long double v = (long double)ct_to_double(val); memcpy(tmp, &v, sizeof v); break; }
        case 'z': {
            const char *s = NULL;
            if (rt_val_is_none(val)) {
                s = NULL;
            } else if (rt_val_is_bytes(val)) {
                s = (const char *)rt_val_bytes_ptr(val)->p;
                ct_keep_ref(owner, val);
            } else if (rt_val_is_int(val) || rt_val_is_bool(val) || rt_val_is_big(val)) {
                uintptr_t u = (uintptr_t)ct_to_u64_wrap(val);
                memcpy(tmp, &u, sizeof u);
                memcpy(ptr, tmp, sz);
                return;
            } else {
                rt_fail_fmt("TypeError", "bytes or integer address expected instead of %s instance", tag_name(val));
            }
            memcpy(tmp, &s, sizeof s);
            break;
        }
        case 'Z': {
            wchar_t *ws = NULL;
            if (rt_val_is_none(val)) {
                ws = NULL;
            } else if (rt_val_is_str(val)) {
                int64_t nw = ct_str_to_wchars(*rt_val_str_ptr(val), NULL, 0);
                ws = (wchar_t *)rt_alloc((size_t)(nw + 1) * sizeof(wchar_t));
                ct_str_to_wchars(*rt_val_str_ptr(val), ws, nw);
                ws[nw] = (wchar_t)0;
                ct_keep_ref(owner, val);
            } else if (rt_val_is_int(val) || rt_val_is_bool(val) || rt_val_is_big(val)) {
                uintptr_t u = (uintptr_t)ct_to_u64_wrap(val);
                memcpy(tmp, &u, sizeof u);
                memcpy(ptr, tmp, sz);
                return;
            } else {
                rt_fail_fmt("TypeError", "unicode string or integer address expected instead of %s instance", tag_name(val));
            }
            memcpy(tmp, &ws, sizeof ws);
            break;
        }
        case 'P': {
            uintptr_t u = 0;
            if (rt_val_is_none(val)) {
                u = 0;
            } else if (rt_val_is_int(val) || rt_val_is_bool(val) || rt_val_is_big(val)) {
                u = (uintptr_t)ct_to_u64_wrap(val);
            } else {
                rt_fail("TypeError", "cannot be converted to pointer");
            }
            memcpy(tmp, &u, sizeof u);
            break;
        }
        case 'O': {
            ct_pyobj_box *box = rt_alloc(sizeof *box);
            box->val = val;
            memcpy(tmp, &box, sizeof box);
            ct_keep_ref(owner, val);
            break;
        }
        default:
            rt_fail("SystemError", "unsupported ctypes scalar typecode");
        }
    } else if (stg->typecode[0] == 'Z') {
        double re = 0.0, im = 0.0;
        ct_to_complex(val, &re, &im);
        if (stg->typecode[1] == 'f') {
            float fr = (float)re, fi = (float)im;
            memcpy(tmp, &fr, sizeof fr);
            memcpy(tmp + sizeof fr, &fi, sizeof fi);
        } else if (stg->typecode[1] == 'd') {
            memcpy(tmp, &re, sizeof re);
            memcpy(tmp + sizeof re, &im, sizeof im);
        } else if (stg->typecode[1] == 'g') {
            long double lr = (long double)re, li = (long double)im;
            memcpy(tmp, &lr, sizeof lr);
            memcpy(tmp + sizeof lr, &li, sizeof li);
        } else {
            rt_fail("SystemError", "unsupported ctypes complex typecode");
        }
    }

    if (stg->swapped && sz > 1u) {
        if (stg->typecode[0] == 'Z' && stg->typecode[1] != '\0') {
            ct_bswap(tmp, sz / 2u);
            ct_bswap(tmp + sz / 2u, sz / 2u);
        } else {
            ct_bswap(tmp, sz);
        }
    }
    memcpy(ptr, tmp, sz);
}

/* ---------- Generic CData read/write (for Array elements, Pointer deref, Struct fields) ---------- */

static rt_val ct_read_cdata_val(rt_class *cls, unsigned char *ptr, rt_val base, int unwrap_simple)
{
    ct_stginfo *stg = ct_stg_of(cls);
    if (!stg) rt_fail("TypeError", "invalid ctypes type");
    if (stg->kind == CT_KIND_SIMPLE && unwrap_simple && stg->direct_simple) {
        return ct_simple_read(stg, ptr);
    }
    rt_cdata *view = ct_cdata_alloc(cls, ptr, stg->size, base);
    return rt_val_obj(&view->hdr);
}

static void ct_write_cdata_val(rt_class *cls, unsigned char *ptr, rt_val owner, rt_val val)
{
    ct_stginfo *stg = ct_stg_of(cls);
    if (!stg) rt_fail("TypeError", "invalid ctypes type");
    if (stg->kind == CT_KIND_SIMPLE) {
        if (ct_is_cdata_obj(val) && rt_class_is_subclass(rt_val_obj_ptr(val)->cls, cls)) {
            rt_cdata *src = (rt_cdata *)rt_val_obj_ptr(val);
            memcpy(ptr, src->b_ptr, (size_t)stg->size);
            if (!rt_val_is_none(src->b_objects)) ct_keep_ref(owner, src->b_objects);
            return;
        }
        ct_simple_write(stg, ptr, owner, val);
        return;
    }
    if (stg->kind == CT_KIND_POINTER) {
        if (rt_val_is_none(val)) {
            memset(ptr, 0, (size_t)stg->size);
            return;
        }
        if (ct_is_cdata_obj(val) && rt_class_is_subclass(rt_val_obj_ptr(val)->cls, cls)) {
            rt_cdata *src = (rt_cdata *)rt_val_obj_ptr(val);
            memcpy(ptr, src->b_ptr, (size_t)stg->size);
            ct_keep_ref(owner, val);
            return;
        }
        if (stg->proto && ct_is_cdata_obj(val)) {
            ct_stginfo *vstg = ct_stg_of(rt_val_obj_ptr(val)->cls);
            if (vstg && vstg->kind == CT_KIND_ARRAY && vstg->proto == stg->proto) {
                unsigned char *ap = ((rt_cdata *)rt_val_obj_ptr(val))->b_ptr;
                memcpy(ptr, &ap, sizeof ap);
                ct_keep_ref(owner, val);
                return;
            }
        }
        rt_fail_fmt("TypeError", "expected %s instance instead of %s", cls->name, tag_name(val));
    }
    if (ct_is_cdata_obj(val) && rt_class_is_subclass(rt_val_obj_ptr(val)->cls, cls)) {
        rt_cdata *src = (rt_cdata *)rt_val_obj_ptr(val);
        memcpy(ptr, src->b_ptr, (size_t)stg->size);
        if (!rt_val_is_none(src->b_objects)) ct_keep_ref(owner, src->b_objects);
        return;
    }
    if (stg->kind == CT_KIND_ARRAY) {
        if (stg->proto) {
            ct_stginfo *pstg = ct_stg_of(stg->proto);
            if (pstg && pstg->kind == CT_KIND_SIMPLE && pstg->typecode[0] == 'c' && pstg->typecode[1] == '\0' && rt_val_is_bytes(val)) {
                if (rt_val_bytes_ptr(val)->len > stg->length) rt_fail("ValueError", "byte string too long");
                memset(ptr, 0, (size_t)stg->size);
                if (rt_val_bytes_ptr(val)->len > 0) memcpy(ptr, rt_val_bytes_ptr(val)->p, (size_t)rt_val_bytes_ptr(val)->len);
                return;
            }
        }
        if (rt_val_is_tuple(val) || rt_val_is_list(val)) {
            rt_val *items = NULL;
            int64_t nitems = 0;
            if (rt_val_is_tuple(val)) { items = rt_val_tuple_ptr(val)->items; nitems = rt_val_tuple_ptr(val)->len; }
            else { rt_list_box(rt_val_list_ptr(val)); items = rt_val_list_ptr(val)->u.v; nitems = rt_val_list_ptr(val)->len; }
            rt_val tmp = rt_val_call(rt_val_class(cls), items, nitems);
            rt_cdata *src = (rt_cdata *)rt_val_obj_ptr(tmp);
            memcpy(ptr, src->b_ptr, (size_t)stg->size);
            ct_keep_ref(owner, tmp);
            return;
        }
    }
    if ((stg->kind == CT_KIND_STRUCT || stg->kind == CT_KIND_UNION) && rt_val_is_tuple(val)) {
        rt_val tmp = rt_val_call(rt_val_class(cls), rt_val_tuple_ptr(val)->items, rt_val_tuple_ptr(val)->len);
        rt_cdata *src = (rt_cdata *)rt_val_obj_ptr(tmp);
        memcpy(ptr, src->b_ptr, (size_t)stg->size);
        ct_keep_ref(owner, tmp);
        return;
    }
    rt_fail_fmt("TypeError", "expected %s instance instead of %s", cls->name, tag_name(val));
}

/* ---------- Helper to install read-write property on a C class ---------- */

static void ct_set_rw_prop(rt_class *cls, const char *name, rt_func *getter, rt_func *setter)
{
    rt_val args[2];
    args[0] = rt_val_func(getter);
    args[1] = setter ? rt_val_func(setter) : rt_val_none();
    rt_val prop = rt_val_call(rt_val_class(&rt_type_property), args, setter ? 2 : 1);
    ntab_put((ntab **)&cls->extra, rt_name_c(name), prop);
    rt_mro_cache_invalidate();
}

/* ---------- Call type.__new__(mcls, name, bases, ns) ---------- */

static rt_val ct_call_type_new(rt_val mcls, rt_val name, rt_val bases, rt_val ns)
{
    rt_val tnew = rt_val_getattr(rt_val_class(&rt_type_type), rt_name_c("__new__"));
    rt_val args[4] = { mcls, name, bases, ns };
    return rt_val_call(tnew, args, 4);
}

/* ---------- Shared metaclass methods ---------- */

static rt_val ct_meta_mul(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail("TypeError", "__mul__ takes 2 arguments");
    if (!rt_val_is_class(a[0])) return rt_not_implemented();
    rt_val rhs = a[1];
    if (!rt_val_is_int(rhs) && !rt_val_is_bool(rhs) && !rt_val_is_big(rhs)) {
        if (rt_val_is_obj(rhs)) {
            rt_val idx;
            if (!rt_obj_special(rhs, "__index__", NULL, 0, &idx)) return rt_not_implemented();
            rhs = idx;
        } else {
            return rt_not_implemented();
        }
    }
    int64_t len = ct_to_i64(rhs);
    if (len < 0) rt_fail_fmt("ValueError", "Array length must be >= 0, not %lld", (long long)len);
    return ct_make_array_type(rt_val_class_ptr(a[0]), len);
}

static rt_val ct_meta_rmul(rt_val *a, int64_t n)
{
    return ct_meta_mul(a, n);
}

static void ct_extract_writable_buf(rt_val src, unsigned char **p_out, int64_t *len_out)
{
    if (ct_is_cdata_obj(src)) {
        rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(src);
        *p_out = cd->b_ptr;
        *len_out = cd->b_size;
        return;
    }
    if (rt_val_is_bytearray(src)) {
        *p_out = rt_val_bytes_ptr(src)->p;
        *len_out = rt_val_bytes_ptr(src)->len;
        return;
    }
    if (rt_val_is_memview(src)) {
        if (rt_val_bytes_ptr(src)->ro) rt_fail("TypeError", "underlying buffer is not writable");
        if (by_strided(src)) by_not_contiguous();
        *p_out = rt_val_bytes_ptr(src)->p;
        *len_out = rt_val_bytes_ptr(src)->len;
        return;
    }
    rt_fail("TypeError", "underlying buffer is not writable");
}

static void ct_extract_readable_buf(rt_val src, const unsigned char **p_out, int64_t *len_out)
{
    if (ct_is_cdata_obj(src)) {
        rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(src);
        *p_out = cd->b_ptr;
        *len_out = cd->b_size;
        return;
    }
    if (by_flat(src, p_out, len_out)) return;
    rt_fail_fmt("TypeError", "a bytes-like object is required, not '%s'", tag_name(src));
}

static rt_val ct_meta_from_buffer(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "from_buffer() takes from 1 to 2 positional arguments (%lld given)", (long long)(n - 1));
    if (!rt_val_is_class(a[0])) rt_fail("TypeError", "from_buffer() requires a ctypes type");
    rt_class *cls = rt_val_class_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cls);
    if (!stg) rt_fail("TypeError", "abstract class");
    int64_t off = (n == 3) ? ct_to_i64(a[2]) : 0;
    if (off < 0) rt_fail("ValueError", "offset cannot be negative");
    unsigned char *bp = NULL;
    int64_t blen = 0;
    ct_extract_writable_buf(a[1], &bp, &blen);
    if (off > blen || stg->size > blen - off) {
        rt_fail_fmt("ValueError", "Buffer size too small (%lld instead of at least %lld bytes)",
                    (long long)blen, (long long)(off + stg->size));
    }
    rt_cdata *cd = ct_cdata_alloc(cls, bp + off, stg->size, a[1]);
    return rt_val_obj(&cd->hdr);
}

static rt_val ct_meta_from_buffer_copy(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "from_buffer_copy() takes from 1 to 2 positional arguments (%lld given)", (long long)(n - 1));
    if (!rt_val_is_class(a[0])) rt_fail("TypeError", "from_buffer_copy() requires a ctypes type");
    rt_class *cls = rt_val_class_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cls);
    if (!stg) rt_fail("TypeError", "abstract class");
    int64_t off = (n == 3) ? ct_to_i64(a[2]) : 0;
    if (off < 0) rt_fail("ValueError", "offset cannot be negative");
    const unsigned char *bp = NULL;
    int64_t blen = 0;
    ct_extract_readable_buf(a[1], &bp, &blen);
    if (off > blen || stg->size > blen - off) {
        rt_fail_fmt("ValueError", "Buffer size too small (%lld instead of at least %lld bytes)",
                    (long long)blen, (long long)(off + stg->size));
    }
    rt_cdata *cd = ct_cdata_alloc(cls, NULL, stg->size, rt_val_none());
    if (stg->size > 0) memcpy(cd->b_ptr, bp + off, (size_t)stg->size);
    return rt_val_obj(&cd->hdr);
}

static rt_val ct_meta_from_address(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "from_address() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    if (!rt_val_is_class(a[0])) rt_fail("TypeError", "from_address() requires a ctypes type");
    rt_class *cls = rt_val_class_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cls);
    if (!stg) rt_fail("TypeError", "abstract class");
    uintptr_t addr = (uintptr_t)ct_to_u64_wrap(a[1]);
    if (addr == 0) rt_fail("ValueError", "NULL pointer access");
    rt_cdata *cd = ct_cdata_alloc(cls, (unsigned char *)addr, stg->size, rt_val_none());
    return rt_val_obj(&cd->hdr);
}

static rt_val ct_meta_from_param(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "from_param() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    if (!rt_val_is_class(a[0])) rt_fail("TypeError", "from_param() requires a ctypes type");
    rt_class *cls = rt_val_class_ptr(a[0]);
    rt_val val = a[1];
    if (ct_is_cdata_obj(val) && rt_class_is_subclass(rt_val_obj_ptr(val)->cls, cls)) return val;
    if (rt_val_is_obj(val) && rt_val_obj_ptr(val)->cls == &ct_carg_class) return val;
    ct_stginfo *stg = ct_stg_of(cls);
    if (stg && stg->kind == CT_KIND_SIMPLE) {
        rt_val args[1] = { val };
        return rt_val_call(a[0], args, 1);
    }
    if (stg && stg->kind == CT_KIND_POINTER) {
        if (rt_val_is_none(val)) return rt_val_call(a[0], NULL, 0);
        if (stg->proto && ct_is_cdata_obj(val)) {
            ct_stginfo *vstg = ct_stg_of(rt_val_obj_ptr(val)->cls);
            if (rt_class_is_subclass(rt_val_obj_ptr(val)->cls, stg->proto) ||
                (vstg && vstg->kind == CT_KIND_ARRAY && vstg->proto == stg->proto)) {
                rt_cdata *cd = ct_cdata_alloc(cls, NULL, stg->size, rt_val_none());
                unsigned char *p = ((rt_cdata *)rt_val_obj_ptr(val))->b_ptr;
                memcpy(cd->b_ptr, &p, sizeof p);
                ct_keep_ref(rt_val_obj(&cd->hdr), val);
                return rt_val_obj(&cd->hdr);
            }
        }
    }
    if (rt_val_is_obj(val)) {
        rt_val ap;
        if (rt_obj_extra_get(rt_val_obj_ptr(val), rt_name_c("_as_parameter_"), &ap)) {
            rt_val args[2] = { a[0], ap };
            return ct_meta_from_param(args, 2);
        }
    }
    rt_fail_fmt("TypeError", "expected %s instance instead of %s", cls->name, tag_name(val));
}

static const char *ct_extract_cstr_name(rt_val v, const char *ctx)
{
    if (rt_val_is_str(v)) {
        const rt_str *s = rt_val_str_ptr(v);
        char *buf = rt_alloc((size_t)s->len + 1u);
        if (s->len > 0) memcpy(buf, s->p, (size_t)s->len);
        buf[s->len] = '\0';
        return buf;
    }
    if (rt_val_is_bytes(v)) {
        const rt_bytes *b = rt_val_bytes_ptr(v);
        char *buf = rt_alloc((size_t)b->len + 1u);
        if (b->len > 0) memcpy(buf, b->p, (size_t)b->len);
        buf[b->len] = '\0';
        return buf;
    }
    rt_fail_fmt("TypeError", "%s must be str or bytes, not %s", ctx, tag_name(v));
}

static rt_val ct_meta_in_dll(rt_val *a, int64_t n)
{
    if (n != 3) rt_fail_fmt("TypeError", "in_dll() takes exactly 2 arguments (%lld given)", (long long)(n - 1));
    if (!rt_val_is_class(a[0])) rt_fail("TypeError", "in_dll() requires a ctypes type");
    rt_class *cls = rt_val_class_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cls);
    if (!stg) rt_fail("TypeError", "abstract class");
    rt_val hval = rt_val_getattr(a[1], rt_name_c("_handle"));
    void *handle = (void *)(uintptr_t)ct_to_u64_wrap(hval);
    const char *name = ct_extract_cstr_name(a[2], "symbol name");
    void *sym = dlsym(handle, name);
    if (!sym) rt_fail_fmt("ValueError", "symbol '%s' not found", name);
    rt_cdata *cd = ct_cdata_alloc(cls, (unsigned char *)sym, stg->size, a[1]);
    return rt_val_obj(&cd->hdr);
}

/* ---------- _CData base methods & properties ---------- */

static rt_val ct_cdata_b_base(rt_val *a, int64_t n)
{
    if (n < 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _CData instance");
    return ((rt_cdata *)rt_val_obj_ptr(a[0]))->b_base;
}

static rt_val ct_cdata_b_needsfree(rt_val *a, int64_t n)
{
    if (n < 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _CData instance");
    return rt_val_int(((rt_cdata *)rt_val_obj_ptr(a[0]))->b_needsfree ? 1 : 0);
}

static rt_val ct_cdata_objects(rt_val *a, int64_t n)
{
    if (n < 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _CData instance");
    return ((rt_cdata *)rt_val_obj_ptr(a[0]))->b_objects;
}

static rt_val ct_cdata_bytes(rt_val *a, int64_t n)
{
    if (n != 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "__bytes__ requires a _CData instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    return rt_bytes_from(cd->b_ptr, cd->b_size);
}

static rt_val ct_cdata_from_outparam(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "__ctypes_from_outparam__ takes no arguments");
    return a[0];
}

static rt_val ct_cdata_setstate(rt_val *a, int64_t n)
{
    if (n != 3 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "__setstate__ takes 2 arguments");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    const unsigned char *p = NULL;
    int64_t len = 0;
    ct_extract_readable_buf(a[2], &p, &len);
    if (len > cd->b_size) len = cd->b_size;
    if (len > 0) memcpy(cd->b_ptr, p, (size_t)len);
    return rt_val_none();
}

/* ---------- PyCSimpleType & _SimpleCData ---------- */

static rt_val ct_simple_meta_new(rt_val *a, int64_t n)
{
    if (n != 4) rt_fail_fmt("TypeError", "PyCSimpleType.__new__() takes 3 arguments (%lld given)", (long long)(n - 1));
    rt_val cls_v = ct_call_type_new(a[0], a[1], a[2], a[3]);
    rt_class *cls = rt_val_class_ptr(cls_v);

    rt_val tv;
    int has_own_type = 0;
    if (rt_val_is_dict(a[3]) && rt_dict_lookup(rt_val_dict_ptr(a[3]), sys_cstr("_type_"), &tv)) {
        has_own_type = 1;
    } else if (!rt_val_is_none(rt_val_getattr_default(cls_v, rt_name_c("_type_"), rt_val_none()))) {
        tv = rt_val_getattr(cls_v, rt_name_c("_type_"));
    } else {
        rt_fail("AttributeError", "class must define a '_type_' attribute");
    }
    if (!rt_val_is_str(tv) || rt_val_str_ptr(tv)->len < 1 || rt_val_str_ptr(tv)->len > 2) {
        rt_fail("TypeError", "class must define a '_type_' string attribute");
    }
    char tc[4];
    memset(tc, 0, sizeof tc);
    memcpy(tc, rt_val_str_ptr(tv)->p, (size_t)rt_val_str_ptr(tv)->len);
    int64_t sz = 0, al = 1;
    int swappable = 0;
    if (!ct_simple_type_info(tc, &sz, &al, &swappable)) {
        rt_fail_fmt("ValueError", "_type_ '%s' not supported", tc);
    }

    int is_swapped_arg = 0;
    rt_val sw_flag;
    if (rt_val_is_dict(a[3]) && rt_dict_lookup(rt_val_dict_ptr(a[3]), sys_cstr("__canopy_ct_swapped__"), &sw_flag)) {
        is_swapped_arg = rt_val_truthy(sw_flag) ? 1 : 0;
    }

    ct_stginfo *stg = ct_stg_alloc(CT_KIND_SIMPLE);
    stg->size = sz;
    stg->align = al;
    stg->length = 1;
    memcpy(stg->typecode, tc, sizeof stg->typecode);
    stg->swapped = is_swapped_arg;
    stg->direct_simple = (has_own_type && cls->nbases >= 1 && cls->bases[0] == &ct_simple_class) ? 1 : 0;
    ct_stg_put(cls, stg);

    if (swappable && !is_swapped_arg) {
        if (sz <= 1) {
            rt_raw_setattr(cls_v, rt_name_c("__ctype_le__"), cls_v);
            rt_raw_setattr(cls_v, rt_name_c("__ctype_be__"), cls_v);
        } else {
            int host_le = ct_host_little_endian();
            size_t nlen = strlen(cls->name);
            char *sname = rt_alloc(nlen + 4u);
            memcpy(sname, cls->name, nlen);
            memcpy(sname + nlen, host_le ? "_be" : "_le", 4u);
            rt_dict *sns = rt_dict_new();
            rt_dict_set(sns, sys_cstr("_type_"), tv);
            rt_dict_set(sns, sys_cstr("__canopy_ct_swapped__"), rt_val_bool(1));
            rt_val mod_v = rt_val_getattr_default(cls_v, rt_name_c("__module__"), sys_cstr("ctypes"));
            rt_dict_set(sns, sys_cstr("__module__"), mod_v);
            rt_val sbases_arr[1] = { rt_val_class(&ct_simple_class) };
            rt_val sbases = rt_val_tuple(rt_tuple_from(1, sbases_arr));
            rt_val sw_args[4] = { a[0], sys_cstr(sname), sbases, rt_val_dict(sns) };
            rt_val sw_cls_v = ct_simple_meta_new(sw_args, 4);
            stg->swapped_cls = rt_val_class_ptr(sw_cls_v);
            ct_stginfo *sw_stg = ct_stg_get_exact(rt_val_class_ptr(sw_cls_v));
            if (sw_stg) {
                sw_stg->swapped_cls = cls;
                sw_stg->direct_simple = stg->direct_simple;
            }
            if (host_le) {
                rt_raw_setattr(cls_v, rt_name_c("__ctype_le__"), cls_v);
                rt_raw_setattr(cls_v, rt_name_c("__ctype_be__"), sw_cls_v);
                rt_raw_setattr(sw_cls_v, rt_name_c("__ctype_le__"), cls_v);
                rt_raw_setattr(sw_cls_v, rt_name_c("__ctype_be__"), sw_cls_v);
            } else {
                rt_raw_setattr(cls_v, rt_name_c("__ctype_be__"), cls_v);
                rt_raw_setattr(cls_v, rt_name_c("__ctype_le__"), sw_cls_v);
                rt_raw_setattr(sw_cls_v, rt_name_c("__ctype_be__"), cls_v);
                rt_raw_setattr(sw_cls_v, rt_name_c("__ctype_le__"), sw_cls_v);
            }
        }
    }
    return cls_v;
}

static rt_val ct_simple_new(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_class(a[0])) rt_fail("TypeError", "_SimpleCData.__new__ requires a type");
    if (n > 2) rt_fail_fmt("TypeError", "%s() takes at most 1 argument (%lld given)", rt_val_class_ptr(a[0])->name, (long long)(n - 1));
    rt_class *cls = rt_val_class_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cls);
    if (!stg || stg->kind != CT_KIND_SIMPLE) rt_fail("TypeError", "abstract class");
    rt_cdata *cd = ct_cdata_alloc(cls, NULL, stg->size, rt_val_none());
    return rt_val_obj(&cd->hdr);
}

static rt_val ct_simple_init(rt_val *a, int64_t n)
{
    if (n < 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _SimpleCData instance");
    if (n > 2) rt_fail_fmt("TypeError", "%s() takes at most 1 argument (%lld given)", rt_val_obj_ptr(a[0])->cls->name, (long long)(n - 1));
    if (n == 2) {
        rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
        ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
        if (stg) ct_simple_write(stg, cd->b_ptr, a[0], a[1]);
    }
    return rt_val_none();
}

static rt_val ct_simple_get_value(rt_val *a, int64_t n)
{
    if (n != 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _SimpleCData instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    if (!stg || stg->kind != CT_KIND_SIMPLE) rt_fail("TypeError", "invalid _SimpleCData object");
    return ct_simple_read(stg, cd->b_ptr);
}

static rt_val ct_simple_set_value(rt_val *a, int64_t n)
{
    if (n != 2 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _SimpleCData instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    if (!stg || stg->kind != CT_KIND_SIMPLE) rt_fail("TypeError", "invalid _SimpleCData object");
    ct_simple_write(stg, cd->b_ptr, a[0], a[1]);
    return rt_val_none();
}

static rt_val ct_simple_repr(rt_val *a, int64_t n)
{
    if (n != 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _SimpleCData instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    rt_val val = ct_simple_get_value(a, 1);
    rt_str vr = rt_val_repr(val);
    size_t mark = g_sb.len;
    sb_puts(cd->hdr.cls->name);
    sb_putc('(');
    sb_put(vr.p, (size_t)vr.len);
    sb_putc(')');
    return rt_val_str(sb_take(mark));
}

static rt_val ct_simple_bool(rt_val *a, int64_t n)
{
    if (n != 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _SimpleCData instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    for (int64_t i = 0; i < cd->b_size; i++) {
        if (cd->b_ptr[i] != 0) return rt_val_bool(1);
    }
    return rt_val_bool(0);
}

static rt_val ct_simple_from_outparam(rt_val *a, int64_t n)
{
    if (n != 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _SimpleCData instance");
    ct_stginfo *stg = ct_stg_of(rt_val_obj_ptr(a[0])->cls);
    if (stg && stg->direct_simple) return ct_simple_get_value(a, 1);
    return a[0];
}

/* ---------- CField descriptor (Structure / Union fields) ---------- */

static uint64_t ct_read_unit_u64(const unsigned char *ptr, int64_t unit_sz, int swapped)
{
    unsigned char tmp[8];
    memset(tmp, 0, sizeof tmp);
    memcpy(tmp, ptr, (size_t)unit_sz);
    if (swapped && unit_sz > 1) ct_bswap(tmp, (size_t)unit_sz);
    uint64_t u = 0;
    if (ct_host_little_endian()) {
        for (int64_t i = unit_sz - 1; i >= 0; i--) u = (u << 8) | (uint64_t)tmp[i];
    } else {
        for (int64_t i = 0; i < unit_sz; i++) u = (u << 8) | (uint64_t)tmp[i];
    }
    return u;
}

static void ct_write_unit_u64(unsigned char *ptr, int64_t unit_sz, int swapped, uint64_t u)
{
    unsigned char tmp[8];
    memset(tmp, 0, sizeof tmp);
    if (ct_host_little_endian()) {
        for (int64_t i = 0; i < unit_sz; i++) tmp[i] = (unsigned char)((u >> (8 * i)) & 0xFFu);
    } else {
        for (int64_t i = 0; i < unit_sz; i++) tmp[unit_sz - 1 - i] = (unsigned char)((u >> (8 * i)) & 0xFFu);
    }
    if (swapped && unit_sz > 1) ct_bswap(tmp, (size_t)unit_sz);
    memcpy(ptr, tmp, (size_t)unit_sz);
}

static rt_val ct_cfield_get(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3) rt_fail("TypeError", "CField.__get__ takes 1 or 2 arguments");
    if (!rt_val_is_obj(a[0]) || rt_val_obj_ptr(a[0])->cls != &ct_cfield_class) rt_fail("TypeError", "expected CField");
    if (rt_val_is_none(a[1])) return a[0];
    if (!ct_is_cdata_obj(a[1])) rt_fail("TypeError", "expected ctypes instance");
    rt_cfield *cf = (rt_cfield *)rt_val_obj_ptr(a[0]);
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[1]);

    if (cf->is_bitfield) {
        ct_stginfo *fstg = ct_stg_of(cf->ctype);
        int unit_bits = (int)(cf->byte_size * 8);
        int swapped = (fstg ? fstg->swapped : 0);
        uint64_t raw = ct_read_unit_u64(cd->b_ptr + cf->offset, cf->byte_size, swapped);
        int shift = cf->swapped ? (unit_bits - cf->bit_offset - cf->bit_size) : cf->bit_offset;
        uint64_t mask = (cf->bit_size >= 64) ? ~UINT64_C(0) : ((UINT64_C(1) << cf->bit_size) - UINT64_C(1));
        uint64_t bits = (raw >> shift) & mask;
        if (fstg && fstg->typecode[0] == '?') return rt_val_bool(bits != 0);
        if (fstg && ct_is_signed_code(fstg->typecode)) {
            uint64_t sign_bit = UINT64_C(1) << (cf->bit_size - 1);
            if (bits & sign_bit) {
                int64_t sval = (int64_t)(bits | ~mask);
                return rt_val_int(sval);
            }
            return rt_val_int((int64_t)bits);
        }
        return ct_u64_val(bits);
    }
    return ct_read_cdata_val(cf->ctype, cd->b_ptr + cf->offset, a[1], 1);
}

static rt_val ct_cfield_set(rt_val *a, int64_t n)
{
    if (n != 3) rt_fail("TypeError", "CField.__set__ takes 2 arguments");
    if (!rt_val_is_obj(a[0]) || rt_val_obj_ptr(a[0])->cls != &ct_cfield_class) rt_fail("TypeError", "expected CField");
    if (!ct_is_cdata_obj(a[1])) rt_fail("TypeError", "expected ctypes instance");
    rt_cfield *cf = (rt_cfield *)rt_val_obj_ptr(a[0]);
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[1]);

    if (cf->is_bitfield) {
        ct_stginfo *fstg = ct_stg_of(cf->ctype);
        int unit_bits = (int)(cf->byte_size * 8);
        int swapped = (fstg ? fstg->swapped : 0);
        uint64_t raw = ct_read_unit_u64(cd->b_ptr + cf->offset, cf->byte_size, swapped);
        int shift = cf->swapped ? (unit_bits - cf->bit_offset - cf->bit_size) : cf->bit_offset;
        uint64_t mask = (cf->bit_size >= 64) ? ~UINT64_C(0) : ((UINT64_C(1) << cf->bit_size) - UINT64_C(1));
        uint64_t val_bits = (fstg && fstg->typecode[0] == '?') ? (rt_val_truthy(a[2]) ? 1u : 0u) : ct_to_u64_wrap(a[2]);
        raw = (raw & ~(mask << shift)) | ((val_bits & mask) << shift);
        ct_write_unit_u64(cd->b_ptr + cf->offset, cf->byte_size, swapped, raw);
        return rt_val_none();
    }
    ct_write_cdata_val(cf->ctype, cd->b_ptr + cf->offset, a[1], a[2]);
    return rt_val_none();
}

static rt_val ct_cfield_repr(rt_val *a, int64_t n)
{
    if (n != 1 || !rt_val_is_obj(a[0]) || rt_val_obj_ptr(a[0])->cls != &ct_cfield_class) rt_fail("TypeError", "expected CField");
    rt_cfield *cf = (rt_cfield *)rt_val_obj_ptr(a[0]);
    char buf[256];
    if (cf->is_bitfield) {
        snprintf(buf, sizeof buf, "<ctypes.CField '%s' type=%s, ofs=%lld, bit_size=%d, bit_offset=%d>",
                 cf->name ? cf->name->s.p : "", cf->ctype ? cf->ctype->name : "?",
                 (long long)cf->offset, (int)cf->bit_size, (int)cf->bit_offset);
    } else {
        snprintf(buf, sizeof buf, "<ctypes.CField '%s' type=%s, ofs=%lld, size=%lld>",
                 cf->name ? cf->name->s.p : "", cf->ctype ? cf->ctype->name : "?",
                 (long long)cf->offset, (long long)cf->byte_size);
    }
    return sys_cstr(buf);
}

static rt_val ct_cfield_prop_offset(rt_val *a, int64_t n) { (void)n; return rt_val_int(((rt_cfield *)rt_val_obj_ptr(a[0]))->offset); }
static rt_val ct_cfield_prop_size(rt_val *a, int64_t n) { (void)n; return rt_val_int(((rt_cfield *)rt_val_obj_ptr(a[0]))->size); }
static rt_val ct_cfield_prop_byte_offset(rt_val *a, int64_t n) { (void)n; return rt_val_int(((rt_cfield *)rt_val_obj_ptr(a[0]))->offset); }
static rt_val ct_cfield_prop_byte_size(rt_val *a, int64_t n) { (void)n; return rt_val_int(((rt_cfield *)rt_val_obj_ptr(a[0]))->byte_size); }
static rt_val ct_cfield_prop_bit_offset(rt_val *a, int64_t n) { (void)n; return rt_val_int(((rt_cfield *)rt_val_obj_ptr(a[0]))->bit_offset); }
static rt_val ct_cfield_prop_bit_size(rt_val *a, int64_t n) { (void)n; return rt_val_int(((rt_cfield *)rt_val_obj_ptr(a[0]))->bit_size); }
static rt_val ct_cfield_prop_is_bitfield(rt_val *a, int64_t n) { (void)n; return rt_val_bool(((rt_cfield *)rt_val_obj_ptr(a[0]))->is_bitfield != 0); }
static rt_val ct_cfield_prop_is_anonymous(rt_val *a, int64_t n) { (void)n; return rt_val_bool(((rt_cfield *)rt_val_obj_ptr(a[0]))->is_anonymous != 0); }
static rt_val ct_cfield_prop_name(rt_val *a, int64_t n) { (void)n; rt_cfield *cf = (rt_cfield *)rt_val_obj_ptr(a[0]); return cf->name ? rt_val_str(cf->name->s) : sys_cstr(""); }
static rt_val ct_cfield_prop_type(rt_val *a, int64_t n) { (void)n; return rt_val_class(((rt_cfield *)rt_val_obj_ptr(a[0]))->ctype); }

/* ---------- Structure & Union layout ---------- */

static int ct_has_swappedbytes(rt_class *cls)
{
    class_ready(cls);
    const rt_name *nm = rt_name_c("_swappedbytes_");
    for (int32_t i = 0; i < cls->nmro; i++) {
        if (ntab_find((const ntab *)cls->mro[i]->extra, nm)) return 1;
    }
    return 0;
}

static rt_val ct_make_cfield_obj(const ct_field_info *fi, int swapped_bits)
{
    rt_cfield *cf = (rt_cfield *)rt_obj_new(&ct_cfield_class, sizeof(rt_cfield));
    cf->name = fi->name;
    cf->ctype = fi->ctype;
    cf->offset = fi->offset;
    cf->byte_size = fi->size;
    cf->bit_offset = fi->bit_offset;
    cf->bit_size = fi->is_bitfield ? fi->bit_size : (int32_t)(fi->size * 8);
    cf->is_bitfield = fi->is_bitfield;
    cf->is_anonymous = fi->is_anonymous;
    cf->swapped = swapped_bits;
    if (fi->is_bitfield) {
        cf->size = ((int64_t)fi->bit_size << 16) + (int64_t)fi->bit_offset;
    } else {
        cf->size = fi->size;
    }
    return rt_val_obj(&cf->hdr);
}

static void ct_promote_anonymous(rt_class *cls, ct_stginfo *inner, int64_t base_offset, int swapped_bits)
{
    if (!inner || !inner->fields) return;
    for (int64_t i = 0; i < inner->nfields; i++) {
        ct_field_info fi = inner->fields[i];
        fi.offset += base_offset;
        rt_val cfv = ct_make_cfield_obj(&fi, swapped_bits);
        ntab_put((ntab **)&cls->extra, fi.name, cfv);
        rt_mro_cache_invalidate();
        if (fi.is_anonymous) {
            ct_stginfo *sub = ct_stg_of(fi.ctype);
            if (sub && (sub->kind == CT_KIND_STRUCT || sub->kind == CT_KIND_UNION)) {
                ct_promote_anonymous(cls, sub, fi.offset, swapped_bits);
            }
        }
    }
}

static void ct_struct_set_fields(rt_class *cls, ct_stginfo *stg, rt_val fields_val, int is_union)
{
    if (stg->finalized) rt_fail("AttributeError", "_fields_ is final");

    int64_t pack = 0;
    const ntab_ent *pe = ntab_find((const ntab *)cls->extra, rt_name_c("_pack_"));
    if (pe) {
        pack = ct_to_i64(pe->v);
        if (pack < 0) rt_fail("ValueError", "The _pack_ attribute must be a non-negative integer");
    }
    stg->pack = (int)pack;

    rt_val anon_set = rt_set_empty(0);
    const ntab_ent *ae = ntab_find((const ntab *)cls->extra, rt_name_c("_anonymous_"));
    if (ae) {
        rt_iter ait = rt_val_iter(ae->v);
        rt_val an;
        while (rt_iter_next(&ait, &an)) {
            if (!rt_val_is_str(an)) rt_fail("TypeError", "_anonymous_ must be a sequence of strings");
            rt_set_add(rt_val_set_ptr(anon_set), an);
        }
    }

    int64_t base_size = 0;
    int64_t base_align = 1;
    int64_t base_nfields = 0;
    ct_field_info *base_fields = NULL;
    if (cls->nbases > 0) {
        ct_stginfo *bstg = ct_stg_of(cls->bases[0]);
        if (bstg && (bstg->kind == CT_KIND_STRUCT || bstg->kind == CT_KIND_UNION) && bstg->nfields > 0) {
            base_size = bstg->size;
            base_align = bstg->align;
            base_nfields = bstg->nfields;
            base_fields = bstg->fields;
        }
    }

    rt_list *flist = rt_list_new();
    rt_iter it = rt_val_iter(fields_val);
    rt_val item;
    while (rt_iter_next(&it, &item)) rt_list_append(flist, item);

    int64_t total_fields = base_nfields + flist->len;
    ct_field_info *arr = total_fields > 0 ? rt_alloc((size_t)total_fields * sizeof *arr) : NULL;
    if (base_nfields > 0 && base_fields) {
        memcpy(arr, base_fields, (size_t)base_nfields * sizeof *arr);
    }

    int64_t cur_off = is_union ? 0 : base_size;
    int64_t max_align = base_align;
    int64_t max_size = base_size;

    int bf_active = 0;
    int64_t bf_bit_cursor = 0;

    int swapped_bits = ct_has_swappedbytes(cls);
    int64_t out_idx = base_nfields;

    for (int64_t i = 0; i < flist->len; i++) {
        rt_val desc = rt_list_item(flist, i);
        if (!rt_val_is_tuple(desc) && !rt_val_is_list(desc)) {
            rt_fail("TypeError", "_fields_ items must be tuples");
        }
        int64_t dlen = (rt_val_is_tuple(desc)) ? rt_val_tuple_ptr(desc)->len : rt_val_list_ptr(desc)->len;
        if (dlen < 2 || dlen > 3) {
            rt_fail("TypeError", "_fields_ tuple must have 2 or 3 items");
        }
        rt_val fname_v = (rt_val_is_tuple(desc)) ? rt_val_tuple_ptr(desc)->items[0] : rt_list_item(rt_val_list_ptr(desc), 0);
        rt_val ftype_v = (rt_val_is_tuple(desc)) ? rt_val_tuple_ptr(desc)->items[1] : rt_list_item(rt_val_list_ptr(desc), 1);
        if (!rt_val_is_str(fname_v)) rt_fail("TypeError", "field name must be a string");
        if (!rt_val_is_class(ftype_v)) rt_fail("TypeError", "second item in _fields_ tuple must be a C type");

        rt_class *fcls = rt_val_class_ptr(ftype_v);
        ct_stginfo *fstg = ct_stg_of(fcls);
        if (!fstg) rt_fail("TypeError", "second item in _fields_ tuple must be a C type");

        int64_t fsz = fstg->size;
        int64_t fal = fstg->align;
        if (pack > 0 && fal > pack) fal = pack;
        if (fal < 1) fal = 1;

        int is_bf = (dlen == 3);
        int32_t bits = 0;
        if (is_bf) {
            if (fstg->kind != CT_KIND_SIMPLE || !ct_is_integer_code(fstg->typecode)) {
                rt_fail_fmt("TypeError", "bit fields not allowed for type %s", fcls->name);
            }
            rt_val bits_v = (rt_val_is_tuple(desc)) ? rt_val_tuple_ptr(desc)->items[2] : rt_list_item(rt_val_list_ptr(desc), 2);
            int64_t b64 = ct_to_i64(bits_v);
            if (b64 <= 0 || b64 > fsz * 8) {
                rt_fail("ValueError", "number of bits invalid for bit field");
            }
            bits = (int32_t)b64;
        }

        int64_t field_off = 0;
        int32_t field_bit_off = 0;
        if (is_union) {
            field_off = 0;
            field_bit_off = 0;
            if (fal > max_align) max_align = fal;
            if (fsz > max_size) max_size = fsz;
        } else if (is_bf) {
            int64_t fbits = fsz * 8;
            int64_t fal_bits = fal * 8;
            if (!bf_active) {
                int64_t rem = cur_off % fal;
                if (rem != 0) cur_off += fal - rem;
                bf_bit_cursor = cur_off * 8;
                bf_active = 1;
            }
            /* GCC/SysV bitfield packing: pack into current alignment unit if it fits, else advance to next unit */
            int64_t unit_start_bit = (bf_bit_cursor / fal_bits) * fal_bits;
            if (bf_bit_cursor + bits > unit_start_bit + fbits) {
                unit_start_bit = ((bf_bit_cursor + fal_bits - 1) / fal_bits) * fal_bits;
                bf_bit_cursor = unit_start_bit;
            }
            field_off = unit_start_bit / 8;
            field_bit_off = (int32_t)(bf_bit_cursor - unit_start_bit);
            bf_bit_cursor += bits;
            int64_t end_byte = (bf_bit_cursor + 7) / 8;
            if (end_byte > cur_off) cur_off = end_byte;
            if (fal > max_align) max_align = fal;
            if (cur_off > max_size) max_size = cur_off;
        } else {
            bf_active = 0;
            int64_t rem = cur_off % fal;
            if (rem != 0) cur_off += fal - rem;
            field_off = cur_off;
            cur_off += fsz;
            if (fal > max_align) max_align = fal;
            if (cur_off > max_size) max_size = cur_off;
        }

        ct_field_info fi;
        memset(&fi, 0, sizeof fi);
        fi.name = rt_name_intern(*rt_val_str_ptr(fname_v));
        fi.ctype = fcls;
        fi.offset = field_off;
        fi.size = fsz;
        fi.bit_offset = field_bit_off;
        fi.bit_size = is_bf ? bits : 0;
        fi.is_bitfield = is_bf;
        fi.is_anonymous = rt_set_has(rt_val_set_ptr(anon_set), fname_v) ? 1 : 0;
        arr[out_idx++] = fi;

        rt_val cfv = ct_make_cfield_obj(&fi, swapped_bits);
        ntab_put((ntab **)&cls->extra, fi.name, cfv);
        rt_mro_cache_invalidate();

        if (fi.is_anonymous) {
            if (fstg->kind != CT_KIND_STRUCT && fstg->kind != CT_KIND_UNION) {
                rt_fail("TypeError", "anonymous field must be Structure or Union");
            }
            ct_promote_anonymous(cls, fstg, fi.offset, swapped_bits);
        }
    }

    if (pack > 0 && max_align > pack) max_align = pack;
    if (max_align < 1) max_align = 1;
    if (max_size > 0) {
        int64_t rem = max_size % max_align;
        if (rem != 0) max_size += max_align - rem;
    }

    stg->fields = arr;
    stg->nfields = out_idx;
    stg->length = out_idx;
    stg->size = max_size;
    stg->align = max_align;
    stg->finalized = 1;
}

static rt_val ct_struct_union_meta_new(rt_val *a, int64_t n, int is_union)
{
    if (n != 4) rt_fail_fmt("TypeError", "%s.__new__() takes 3 arguments (%lld given)",
                            is_union ? "UnionType" : "PyCStructType", (long long)(n - 1));
    rt_val fields_v;
    int has_fields = 0;
    rt_val ns_for_new = a[3];
    if (rt_val_is_dict(a[3]) && rt_dict_lookup(rt_val_dict_ptr(a[3]), sys_cstr("_fields_"), &fields_v)) {
        has_fields = 1;
        rt_dict *copy = rt_dict_new();
        rt_dict *src = rt_val_dict_ptr(a[3]);
        for (int64_t i = 0; i < src->nent; i++) {
            if (rt_val_is_dummy(src->ent[i].key)) continue;
            if (rt_val_is_str(src->ent[i].key) && rt_val_str_ptr(src->ent[i].key)->len == 8 &&
                memcmp(rt_val_str_ptr(src->ent[i].key)->p, "_fields_", 8) == 0) {
                continue;
            }
            rt_dict_set(copy, src->ent[i].key, src->ent[i].value);
        }
        ns_for_new = rt_val_dict(copy);
    }

    rt_val cls_v = ct_call_type_new(a[0], a[1], a[2], ns_for_new);
    rt_class *cls = rt_val_class_ptr(cls_v);

    ct_stginfo *stg = ct_stg_alloc(is_union ? CT_KIND_UNION : CT_KIND_STRUCT);
    if (cls->nbases > 0) {
        ct_stginfo *bstg = ct_stg_of(cls->bases[0]);
        if (bstg && (bstg->kind == CT_KIND_STRUCT || bstg->kind == CT_KIND_UNION)) {
            stg->size = bstg->size;
            stg->align = bstg->align;
            stg->fields = bstg->fields;
            stg->nfields = bstg->nfields;
            stg->length = bstg->nfields;
        }
    }
    ct_stg_put(cls, stg);

    if (has_fields) {
        rt_val_setattr(cls_v, rt_name_c("_fields_"), fields_v);
    }
    return cls_v;
}

static rt_val ct_struct_meta_new(rt_val *a, int64_t n) { return ct_struct_union_meta_new(a, n, 0); }
static rt_val ct_union_meta_new(rt_val *a, int64_t n) { return ct_struct_union_meta_new(a, n, 1); }

static rt_val ct_struct_union_meta_setattr(rt_val *a, int64_t n, int is_union)
{
    if (n != 3) rt_fail("TypeError", "__setattr__ takes 2 arguments");
    if (!rt_val_is_class(a[0])) rt_fail("TypeError", "expected ctypes type");
    if (!rt_val_is_str(a[1])) rt_fail("TypeError", "attribute name must be string");
    const rt_name *nm = rt_name_intern(*rt_val_str_ptr(a[1]));
    if (rt_val_str_ptr(a[1])->len == 8 && memcmp(rt_val_str_ptr(a[1])->p, "_fields_", 8) == 0) {
        rt_class *cls = rt_val_class_ptr(a[0]);
        ct_stginfo *stg = ct_stg_get_exact(cls);
        if (!stg) {
            stg = ct_stg_alloc(is_union ? CT_KIND_UNION : CT_KIND_STRUCT);
            ct_stg_put(cls, stg);
        }
        ct_struct_set_fields(cls, stg, a[2], is_union);
        rt_raw_setattr(a[0], nm, a[2]);
        return rt_val_none();
    }
    rt_raw_setattr(a[0], nm, a[2]);
    return rt_val_none();
}

static rt_val ct_struct_meta_setattr(rt_val *a, int64_t n) { return ct_struct_union_meta_setattr(a, n, 0); }
static rt_val ct_union_meta_setattr(rt_val *a, int64_t n) { return ct_struct_union_meta_setattr(a, n, 1); }

static rt_val ct_struct_new(rt_val *a, int64_t n)
{
    (void)n;
    if (!rt_val_is_class(a[0])) rt_fail("TypeError", "Structure.__new__ requires a type");
    rt_class *cls = rt_val_class_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cls);
    if (!stg) rt_fail("TypeError", "abstract class");
    rt_cdata *cd = ct_cdata_alloc(cls, NULL, stg->size, rt_val_none());
    return rt_val_obj(&cd->hdr);
}

static rt_val ct_struct_init(rt_val *a, int64_t n)
{
    (void)n;
    if (!ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected Structure or Union instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    if (!stg) return rt_val_none();

    rt_tuple *pos = (rt_val_is_tuple(a[1])) ? rt_val_tuple_ptr(a[1]) : NULL;
    rt_dict *kw = (rt_val_is_dict(a[2])) ? rt_val_dict_ptr(a[2]) : NULL;
    int64_t npos = pos ? pos->len : 0;

    if (stg->kind == CT_KIND_UNION && npos > 1) {
        rt_fail("TypeError", "too many initializers");
    }
    if (npos > stg->nfields) {
        rt_fail("TypeError", "too many initializers");
    }
    for (int64_t i = 0; i < npos; i++) {
        const rt_name *fn = stg->fields[i].name;
        if (kw) {
            rt_val dummy;
            if (rt_dict_lookup(kw, rt_val_str(fn->s), &dummy)) {
                rt_fail_fmt("TypeError", "duplicate values for field '%s'", fn->s.p);
            }
        }
        rt_val_setattr(a[0], fn, pos->items[i]);
    }
    if (kw && kw->len > 0) {
        for (int64_t i = 0; i < kw->nent; i++) {
            if (rt_val_is_dummy(kw->ent[i].key)) continue;
            if (!rt_val_is_str(kw->ent[i].key)) continue;
            const rt_name *kn = rt_name_intern(*rt_val_str_ptr(kw->ent[i].key));
            rt_val_setattr(a[0], kn, kw->ent[i].value);
        }
    }
    return rt_val_none();
}

/* ---------- PyCArrayType & Array ---------- */

static rt_val ct_char_arr_get_value(rt_val *a, int64_t n)
{
    if (n != 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected Array instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    int64_t len = cd->b_length;
    int64_t slen = 0;
    while (slen < len && cd->b_ptr[slen] != 0) slen++;
    return rt_bytes_from(cd->b_ptr, slen);
}

static rt_val ct_char_arr_set_value(rt_val *a, int64_t n)
{
    if (n != 2 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected Array instance");
    if (!rt_val_is_bytes(a[1])) rt_fail_fmt("TypeError", "bytes expected instead of %s instance", tag_name(a[1]));
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    int64_t slen = rt_val_bytes_ptr(a[1])->len;
    if (slen > cd->b_length) rt_fail("ValueError", "byte string too long");
    if (slen > 0) memcpy(cd->b_ptr, rt_val_bytes_ptr(a[1])->p, (size_t)slen);
    if (slen < cd->b_length) cd->b_ptr[slen] = 0;
    return rt_val_none();
}

static rt_val ct_char_arr_get_raw(rt_val *a, int64_t n)
{
    if (n != 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected Array instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    return rt_bytes_from(cd->b_ptr, cd->b_length);
}

static rt_val ct_char_arr_set_raw(rt_val *a, int64_t n)
{
    if (n != 2 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected Array instance");
    const unsigned char *p = NULL;
    int64_t slen = 0;
    ct_extract_readable_buf(a[1], &p, &slen);
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    if (slen > cd->b_length) rt_fail("ValueError", "byte string too long");
    if (slen > 0) memcpy(cd->b_ptr, p, (size_t)slen);
    return rt_val_none();
}

static rt_val ct_wchar_arr_get_value(rt_val *a, int64_t n)
{
    if (n != 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected Array instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    const wchar_t *wp = (const wchar_t *)cd->b_ptr;
    int64_t slen = 0;
    while (slen < cd->b_length && wp[slen] != (wchar_t)0) slen++;
    return rt_val_str(ct_wchars_to_str(wp, slen));
}

static rt_val ct_wchar_arr_set_value(rt_val *a, int64_t n)
{
    if (n != 2 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected Array instance");
    if (!rt_val_is_str(a[1])) rt_fail_fmt("TypeError", "unicode string expected instead of %s instance", tag_name(a[1]));
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    int64_t nw = ct_str_to_wchars(*rt_val_str_ptr(a[1]), NULL, 0);
    if (nw > cd->b_length) rt_fail("ValueError", "string too long");
    wchar_t *wp = (wchar_t *)cd->b_ptr;
    ct_str_to_wchars(*rt_val_str_ptr(a[1]), wp, cd->b_length);
    if (nw < cd->b_length) wp[nw] = (wchar_t)0;
    return rt_val_none();
}

SYS_FUNC(ctf_char_arr_get_val, ct_char_arr_get_value, "c_char_Array.value");
SYS_FUNC(ctf_char_arr_set_val, ct_char_arr_set_value, "c_char_Array.value");
SYS_FUNC(ctf_char_arr_get_raw, ct_char_arr_get_raw, "c_char_Array.raw");
SYS_FUNC(ctf_char_arr_set_raw, ct_char_arr_set_raw, "c_char_Array.raw");
SYS_FUNC(ctf_wchar_arr_get_val, ct_wchar_arr_get_value, "c_wchar_Array.value");
SYS_FUNC(ctf_wchar_arr_set_val, ct_wchar_arr_set_value, "c_wchar_Array.value");

static rt_val ct_array_meta_new(rt_val *a, int64_t n)
{
    if (n != 4) rt_fail_fmt("TypeError", "PyCArrayType.__new__() takes 3 arguments (%lld given)", (long long)(n - 1));
    rt_val cls_v = ct_call_type_new(a[0], a[1], a[2], a[3]);
    rt_class *cls = rt_val_class_ptr(cls_v);

    rt_val tv = rt_val_getattr_default(cls_v, rt_name_c("_type_"), rt_val_none());
    rt_val lv = rt_val_getattr_default(cls_v, rt_name_c("_length_"), rt_val_none());
    if (!rt_val_is_class(tv)) rt_fail("TypeError", "_type_ must have storage info");
    ct_stginfo *estg = ct_stg_of(rt_val_class_ptr(tv));
    if (!estg) rt_fail("TypeError", "_type_ must have storage info");
    if (rt_val_is_none(lv)) rt_fail("AttributeError", "class must define a '_length_' attribute");
    int64_t length = ct_to_i64(lv);
    if (length < 0) rt_fail("ValueError", "The '_length_' attribute must not be negative");
    if (estg->size > 0 && length > INT64_MAX / estg->size) rt_fail("OverflowError", "array too large");

    ct_stginfo *stg = ct_stg_alloc(CT_KIND_ARRAY);
    stg->proto = rt_val_class_ptr(tv);
    stg->length = length;
    stg->size = estg->size * length;
    stg->align = estg->align;
    ct_stg_put(cls, stg);

    if (estg->kind == CT_KIND_SIMPLE && estg->typecode[1] == '\0') {
        if (estg->typecode[0] == 'c') {
            ct_set_rw_prop(cls, "value", &ctf_char_arr_get_val, &ctf_char_arr_set_val);
            ct_set_rw_prop(cls, "raw", &ctf_char_arr_get_raw, &ctf_char_arr_set_raw);
        } else if (estg->typecode[0] == 'u') {
            ct_set_rw_prop(cls, "value", &ctf_wchar_arr_get_val, &ctf_wchar_arr_set_val);
        }
    }
    return cls_v;
}

static rt_val ct_make_array_type(rt_class *elem_cls, int64_t length)
{
    ct_ensure_roots();
    for (size_t i = 0; i < ct_arr_len; i++) {
        if (ct_arr_cache[i].elem == elem_cls && ct_arr_cache[i].len == length) {
            return rt_val_class(ct_arr_cache[i].arr_cls);
        }
    }
    char name_buf[256];
    snprintf(name_buf, sizeof name_buf, "%s_Array_%lld", elem_cls->name, (long long)length);
    rt_dict *ns = rt_dict_new();
    rt_dict_set(ns, sys_cstr("_type_"), rt_val_class(elem_cls));
    rt_dict_set(ns, sys_cstr("_length_"), rt_val_int(length));
    rt_val bases_arr[1] = { rt_val_class(&ct_array_class) };
    rt_val bases = rt_val_tuple(rt_tuple_from(1, bases_arr));
    rt_val args[4] = { rt_val_class(&ct_meta_array), sys_cstr(name_buf), bases, rt_val_dict(ns) };
    rt_val arr_cls_v = ct_array_meta_new(args, 4);

    if (ct_arr_len >= ct_arr_cap) {
        size_t ncap = ct_arr_cap ? ct_arr_cap * 2u : 32u;
        ct_arr_cache_ent *nc = rt_alloc(ncap * sizeof *nc);
        if (ct_arr_cache) memcpy(nc, ct_arr_cache, ct_arr_len * sizeof *nc);
        ct_arr_cache = nc;
        ct_arr_cap = ncap;
    }
    ct_arr_cache[ct_arr_len].elem = elem_cls;
    ct_arr_cache[ct_arr_len].len = length;
    ct_arr_cache[ct_arr_len].arr_cls = rt_val_class_ptr(arr_cls_v);
    ct_arr_len++;
    return arr_cls_v;
}

static rt_val ct_array_new(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_class(a[0])) rt_fail("TypeError", "Array.__new__ requires a type");
    rt_class *cls = rt_val_class_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cls);
    if (!stg || stg->kind != CT_KIND_ARRAY) rt_fail("TypeError", "abstract class");
    rt_cdata *cd = ct_cdata_alloc(cls, NULL, stg->size, rt_val_none());
    return rt_val_obj(&cd->hdr);
}

static rt_val ct_array_init(rt_val *a, int64_t n)
{
    if (n < 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected Array instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    if (!stg || stg->kind != CT_KIND_ARRAY) return rt_val_none();
    int64_t ninit = n - 1;
    if (ninit > stg->length) rt_fail("IndexError", "too many initializers");
    ct_stginfo *estg = ct_stg_of(stg->proto);
    int64_t esz = estg ? estg->size : 0;
    for (int64_t i = 0; i < ninit; i++) {
        ct_write_cdata_val(stg->proto, cd->b_ptr + i * esz, a[0], a[i + 1]);
    }
    return rt_val_none();
}

static rt_val ct_array_len(rt_val *a, int64_t n)
{
    if (n != 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected Array instance");
    return rt_val_int(((rt_cdata *)rt_val_obj_ptr(a[0]))->b_length);
}

static rt_val ct_array_getitem(rt_val *a, int64_t n)
{
    if (n != 2 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected Array instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    ct_stginfo *estg = ct_stg_of(stg->proto);
    int64_t esz = estg ? estg->size : 0;
    int64_t len = cd->b_length;

    rt_val s0, s1, s2;
    if (rt_slice_unpack(a[1], &s0, &s1, &s2)) {
        bool ha = false, hb = false, hc = false;
        int64_t ia = 0, ib = 0, ic = 1;
        slice_bound(s0, &ha, &ia, false);
        slice_bound(s1, &hb, &ib, false);
        slice_bound(s2, &hc, &ic, false);
        int64_t start = 0, step = 1;
        int64_t cnt = slice_adjust(len, ha, ia, hb, ib, hc, ic, &start, &step);
        if (cnt < 0) cnt = 0;
        if (estg && estg->kind == CT_KIND_SIMPLE && estg->typecode[1] == '\0') {
            if (estg->typecode[0] == 'c') {
                rt_bytes *rb = by_alloc(cnt, cnt);
                for (int64_t k = 0; k < cnt; k++) rb->p[k] = cd->b_ptr[start + k * step];
                return by_val(RT_T_BYTES, rb);
            }
            if (estg->typecode[0] == 'u') {
                const wchar_t *wp = (const wchar_t *)cd->b_ptr;
                wchar_t *tmp = cnt > 0 ? rt_alloc_atomic((size_t)cnt * sizeof(wchar_t)) : NULL;
                for (int64_t k = 0; k < cnt; k++) tmp[k] = wp[start + k * step];
                return rt_val_str(ct_wchars_to_str(tmp, cnt));
            }
        }
        rt_list *res = rt_list_new();
        for (int64_t k = 0; k < cnt; k++) {
            int64_t idx = start + k * step;
            rt_list_append(res, ct_read_cdata_val(stg->proto, cd->b_ptr + idx * esz, a[0], 1));
        }
        return rt_val_list(res);
    }

    int64_t idx = ct_to_i64(a[1]);
    if (idx < 0) idx += len;
    if (idx < 0 || idx >= len) rt_fail("IndexError", "invalid index");
    return ct_read_cdata_val(stg->proto, cd->b_ptr + idx * esz, a[0], 1);
}

static rt_val ct_array_setitem(rt_val *a, int64_t n)
{
    if (n != 3 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected Array instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    ct_stginfo *estg = ct_stg_of(stg->proto);
    int64_t esz = estg ? estg->size : 0;
    int64_t len = cd->b_length;

    rt_val s0, s1, s2;
    if (rt_slice_unpack(a[1], &s0, &s1, &s2)) {
        bool ha = false, hb = false, hc = false;
        int64_t ia = 0, ib = 0, ic = 1;
        slice_bound(s0, &ha, &ia, false);
        slice_bound(s1, &hb, &ib, false);
        slice_bound(s2, &hc, &ic, false);
        int64_t start = 0, step = 1;
        int64_t cnt = slice_adjust(len, ha, ia, hb, ib, hc, ic, &start, &step);
        if (cnt < 0) cnt = 0;
        if (estg && estg->kind == CT_KIND_SIMPLE && estg->typecode[1] == '\0' && estg->typecode[0] == 'c' && rt_val_is_bytes(a[2])) {
            if (rt_val_bytes_ptr(a[2])->len != cnt) rt_fail("ValueError", "Can only assign sequence of same size");
            for (int64_t k = 0; k < cnt; k++) cd->b_ptr[start + k * step] = rt_val_bytes_ptr(a[2])->p[k];
            return rt_val_none();
        }
        rt_list *vals = rt_list_new();
        rt_iter it = rt_val_iter(a[2]);
        rt_val item;
        while (rt_iter_next(&it, &item)) rt_list_append(vals, item);
        if (vals->len != cnt) rt_fail("ValueError", "Can only assign sequence of same size");
        for (int64_t k = 0; k < cnt; k++) {
            int64_t idx = start + k * step;
            ct_write_cdata_val(stg->proto, cd->b_ptr + idx * esz, a[0], rt_list_item(vals, k));
        }
        return rt_val_none();
    }

    int64_t idx = ct_to_i64(a[1]);
    if (idx < 0) idx += len;
    if (idx < 0 || idx >= len) rt_fail("IndexError", "invalid index");
    ct_write_cdata_val(stg->proto, cd->b_ptr + idx * esz, a[0], a[2]);
    return rt_val_none();
}

static rt_val ct_array_iter(rt_val *a, int64_t n)
{
    if (n != 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected Array instance");
    rt_ct_arr_iter *it = (rt_ct_arr_iter *)rt_obj_new(&ct_arr_iter_class, sizeof(rt_ct_arr_iter));
    it->arr = a[0];
    it->idx = 0;
    it->len = ((rt_cdata *)rt_val_obj_ptr(a[0]))->b_length;
    return rt_val_obj(&it->hdr);
}

static rt_val ct_arr_iter_self(rt_val *a, int64_t n)
{
    (void)n;
    return a[0];
}

static rt_val ct_arr_iter_next(rt_val *a, int64_t n)
{
    (void)n;
    rt_ct_arr_iter *it = (rt_ct_arr_iter *)rt_val_obj_ptr(a[0]);
    if (it->idx >= it->len) rt_fail("StopIteration", "");
    rt_val args[2] = { it->arr, rt_val_int(it->idx++) };
    return ct_array_getitem(args, 2);
}

/* ---------- PyCPointerType & _Pointer ---------- */

static rt_val ct_ptr_meta_new(rt_val *a, int64_t n)
{
    if (n != 4) rt_fail_fmt("TypeError", "PyCPointerType.__new__() takes 3 arguments (%lld given)", (long long)(n - 1));
    rt_val cls_v = ct_call_type_new(a[0], a[1], a[2], a[3]);
    rt_class *cls = rt_val_class_ptr(cls_v);

    ct_stginfo *stg = ct_stg_alloc(CT_KIND_POINTER);
    stg->size = (int64_t)sizeof(void *);
    stg->align = (int64_t)_Alignof(void *);
    stg->length = 1;

    rt_val tv;
    if (rt_val_is_dict(a[3]) && rt_dict_lookup(rt_val_dict_ptr(a[3]), sys_cstr("_type_"), &tv)) {
        if (!rt_val_is_class(tv) || !ct_stg_of(rt_val_class_ptr(tv))) {
            rt_fail("TypeError", "_type_ must be a type");
        }
        stg->proto = rt_val_class_ptr(tv);
        rt_raw_setattr(tv, rt_name_c("__pointer_type__"), cls_v);
    }
    ct_stg_put(cls, stg);
    return cls_v;
}

static rt_val ct_ptr_meta_set_type(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_val_is_class(a[0])) rt_fail("TypeError", "set_type() takes 1 argument");
    if (!rt_val_is_class(a[1]) || !ct_stg_of(rt_val_class_ptr(a[1]))) rt_fail("TypeError", "_type_ must be a type");
    rt_class *cls = rt_val_class_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cls);
    if (!stg || stg->kind != CT_KIND_POINTER) rt_fail("TypeError", "not a pointer type");
    stg->proto = rt_val_class_ptr(a[1]);
    rt_raw_setattr(a[0], rt_name_c("_type_"), a[1]);
    rt_raw_setattr(a[1], rt_name_c("__pointer_type__"), a[0]);
    return rt_val_none();
}

static rt_val ct_ptr_new(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_class(a[0])) rt_fail("TypeError", "_Pointer.__new__ requires a type");
    rt_class *cls = rt_val_class_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cls);
    if (!stg || stg->kind != CT_KIND_POINTER) rt_fail("TypeError", "abstract class");
    rt_cdata *cd = ct_cdata_alloc(cls, NULL, stg->size, rt_val_none());
    return rt_val_obj(&cd->hdr);
}

static rt_val ct_ptr_init(rt_val *a, int64_t n)
{
    if (n < 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _Pointer instance");
    if (n > 2) rt_fail_fmt("TypeError", "%s() takes at most 1 argument (%lld given)", rt_val_obj_ptr(a[0])->cls->name, (long long)(n - 1));
    if (n == 1 || rt_val_is_none(a[1])) return rt_val_none();
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    if (!stg || !stg->proto) rt_fail("TypeError", "pointer type has no _type_");
    if (!ct_is_cdata_obj(a[1]) || !rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, stg->proto)) {
        rt_fail_fmt("TypeError", "expected %s instead of %s", stg->proto->name, tag_name(a[1]));
    }
    unsigned char *target = ((rt_cdata *)rt_val_obj_ptr(a[1]))->b_ptr;
    memcpy(cd->b_ptr, &target, sizeof target);
    ct_keep_ref(a[0], a[1]);
    return rt_val_none();
}

static rt_val ct_ptr_get_contents(rt_val *a, int64_t n)
{
    if (n != 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _Pointer instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    if (!stg || !stg->proto) rt_fail("TypeError", "pointer type has no _type_");
    unsigned char *target = NULL;
    memcpy(&target, cd->b_ptr, sizeof target);
    if (!target) rt_fail("ValueError", "NULL pointer access");
    return ct_read_cdata_val(stg->proto, target, a[0], 0);
}

static rt_val ct_ptr_set_contents(rt_val *a, int64_t n)
{
    if (n != 2 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _Pointer instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    if (!stg || !stg->proto) rt_fail("TypeError", "pointer type has no _type_");
    if (!ct_is_cdata_obj(a[1]) || !rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, stg->proto)) {
        rt_fail_fmt("TypeError", "expected %s instead of %s", stg->proto->name, tag_name(a[1]));
    }
    unsigned char *target = ((rt_cdata *)rt_val_obj_ptr(a[1]))->b_ptr;
    memcpy(cd->b_ptr, &target, sizeof target);
    ct_keep_ref(a[0], a[1]);
    return rt_val_none();
}

static rt_val ct_ptr_getitem(rt_val *a, int64_t n)
{
    if (n != 2 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _Pointer instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    if (!stg || !stg->proto) rt_fail("TypeError", "pointer type has no _type_");
    unsigned char *target = NULL;
    memcpy(&target, cd->b_ptr, sizeof target);
    if (!target) rt_fail("ValueError", "NULL pointer access");
    ct_stginfo *pstg = ct_stg_of(stg->proto);
    int64_t esz = pstg ? pstg->size : 0;

    rt_val s0, s1, s2;
    if (rt_slice_unpack(a[1], &s0, &s1, &s2)) {
        if (rt_val_is_none(s1)) rt_fail("ValueError", "slice stop is required");
        int64_t start = (rt_val_is_none(s0)) ? 0 : ct_to_i64(s0);
        int64_t stop = ct_to_i64(s1);
        int64_t step = (rt_val_is_none(s2)) ? 1 : ct_to_i64(s2);
        if (step == 0) rt_fail("ValueError", "slice step cannot be zero");
        int64_t cnt = 0;
        if (step > 0 && start < stop) cnt = (stop - start - 1) / step + 1;
        else if (step < 0 && start > stop) cnt = (start - stop - 1) / (-step) + 1;
        if (pstg && pstg->kind == CT_KIND_SIMPLE && pstg->typecode[1] == '\0') {
            if (pstg->typecode[0] == 'c') {
                rt_bytes *rb = by_alloc(cnt, cnt);
                for (int64_t k = 0; k < cnt; k++) rb->p[k] = target[start + k * step];
                return by_val(RT_T_BYTES, rb);
            }
            if (pstg->typecode[0] == 'u') {
                const wchar_t *wp = (const wchar_t *)target;
                wchar_t *tmp = cnt > 0 ? rt_alloc_atomic((size_t)cnt * sizeof(wchar_t)) : NULL;
                for (int64_t k = 0; k < cnt; k++) tmp[k] = wp[start + k * step];
                return rt_val_str(ct_wchars_to_str(tmp, cnt));
            }
        }
        rt_list *res = rt_list_new();
        for (int64_t k = 0; k < cnt; k++) {
            int64_t idx = start + k * step;
            rt_list_append(res, ct_read_cdata_val(stg->proto, target + idx * esz, a[0], 1));
        }
        return rt_val_list(res);
    }

    int64_t idx = ct_to_i64(a[1]);
    return ct_read_cdata_val(stg->proto, target + idx * esz, a[0], 1);
}

static rt_val ct_ptr_setitem(rt_val *a, int64_t n)
{
    if (n != 3 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _Pointer instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    if (!stg || !stg->proto) rt_fail("TypeError", "pointer type has no _type_");
    unsigned char *target = NULL;
    memcpy(&target, cd->b_ptr, sizeof target);
    if (!target) rt_fail("ValueError", "NULL pointer access");
    ct_stginfo *pstg = ct_stg_of(stg->proto);
    int64_t esz = pstg ? pstg->size : 0;
    int64_t idx = ct_to_i64(a[1]);
    ct_write_cdata_val(stg->proto, target + idx * esz, a[0], a[2]);
    return rt_val_none();
}

static rt_val ct_ptr_bool(rt_val *a, int64_t n)
{
    if (n != 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected _Pointer instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    void *p = NULL;
    memcpy(&p, cd->b_ptr, sizeof p);
    return rt_val_bool(p != NULL);
}

/* ---------- Pointer argument extraction ---------- */

static void *ct_arg_as_ptr(rt_val v)
{
    if (rt_val_is_none(v)) return NULL;
    if (rt_val_is_int(v) || rt_val_is_bool(v) || rt_val_is_big(v)) {
        return (void *)(uintptr_t)ct_to_u64_wrap(v);
    }
    if (rt_val_is_bytes(v) || rt_val_is_bytearray(v) || rt_val_is_memview(v)) {
        if (by_strided(v)) by_not_contiguous();
        return (void *)rt_val_bytes_ptr(v)->p;
    }
    if (rt_val_is_obj(v) && rt_val_obj_ptr(v)->cls == &ct_carg_class) {
        return (void *)((rt_carg *)rt_val_obj_ptr(v))->ptr;
    }
    if (ct_is_cdata_obj(v)) {
        rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(v);
        ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
        if (stg) {
            if (stg->kind == CT_KIND_POINTER || stg->kind == CT_KIND_FUNCPTR) {
                void *p = NULL;
                memcpy(&p, cd->b_ptr, sizeof p);
                return p;
            }
            if (stg->kind == CT_KIND_SIMPLE && stg->typecode[1] == '\0' &&
                (stg->typecode[0] == 'P' || stg->typecode[0] == 'z' || stg->typecode[0] == 'Z')) {
                void *p = NULL;
                memcpy(&p, cd->b_ptr, sizeof p);
                return p;
            }
        }
        return (void *)cd->b_ptr;
    }
    if (rt_val_is_obj(v)) {
        rt_val ap;
        if (rt_obj_extra_get(rt_val_obj_ptr(v), rt_name_c("_as_parameter_"), &ap)) {
            return ct_arg_as_ptr(ap);
        }
    }
    rt_fail("TypeError", "cannot be converted to pointer");
}

/* ---------- libffi type mapping, calls, and closure callbacks ---------- */

static ffi_type *ct_ffi_type_for_stg(ct_stginfo *stg);

static ffi_type *ct_ffi_type_for_simple(const ct_stginfo *stg)
{
    if (stg->typecode[1] != '\0') {
        rt_fail("TypeError", "complex ctypes types are not supported in FFI calls");
    }
    switch (stg->typecode[0]) {
    case '?': return &ffi_type_uint8;
    case 'c': return &ffi_type_schar;
    case 'b': return &ffi_type_sint8;
    case 'B': return &ffi_type_uint8;
    case 'h': return &ffi_type_sint16;
    case 'H': return &ffi_type_uint16;
    case 'i': return &ffi_type_sint;
    case 'I': return &ffi_type_uint;
    case 'l': return &ffi_type_slong;
    case 'L': return &ffi_type_ulong;
    case 'q': return &ffi_type_sint64;
    case 'Q': return &ffi_type_uint64;
    case 'f': return &ffi_type_float;
    case 'd': return &ffi_type_double;
    case 'g': return &ffi_type_longdouble;
    case 'u':
        if (sizeof(wchar_t) == 2) return &ffi_type_uint16;
        return &ffi_type_sint32;
    case 'z':
    case 'Z':
    case 'P':
    case 'O':
        return &ffi_type_pointer;
    default:
        return &ffi_type_sint;
    }
}

static size_t ct_ffi_count_flat_elems(ct_stginfo *stg)
{
    if (!stg) return 0;
    if (stg->kind == CT_KIND_ARRAY) {
        ct_stginfo *es = ct_stg_of(stg->proto);
        if (stg->length <= 0) return 0;
        return (size_t)stg->length * ct_ffi_count_flat_elems(es);
    }
    return 1u;
}

static void ct_ffi_fill_flat_elems(ct_stginfo *stg, ffi_type **out, size_t *pos)
{
    if (!stg) return;
    if (stg->kind == CT_KIND_ARRAY) {
        ct_stginfo *es = ct_stg_of(stg->proto);
        for (int64_t i = 0; i < stg->length; i++) {
            ct_ffi_fill_flat_elems(es, out, pos);
        }
        return;
    }
    out[(*pos)++] = ct_ffi_type_for_stg(stg);
}

static ffi_type *ct_ffi_make_opaque_struct(int64_t size, int64_t align)
{
    ffi_type *chunk = &ffi_type_uint8;
    int64_t csz = 1;
    if (align >= 8 && size > 0 && (size % 8) == 0) { chunk = &ffi_type_uint64; csz = 8; }
    else if (align >= 4 && size > 0 && (size % 4) == 0) { chunk = &ffi_type_uint32; csz = 4; }
    else if (align >= 2 && size > 0 && (size % 2) == 0) { chunk = &ffi_type_uint16; csz = 2; }
    size_t cnt = (size > 0) ? (size_t)(size / csz) : 1u;
    ffi_type *ft = (ffi_type *)malloc(sizeof(ffi_type));
    ffi_type **elems = (ffi_type **)malloc((cnt + 1u) * sizeof(ffi_type *));
    if (!ft || !elems) rt_fail("MemoryError", "out of memory");
    for (size_t i = 0; i < cnt; i++) elems[i] = chunk;
    elems[cnt] = NULL;
    ft->size = 0;
    ft->alignment = 0;
    ft->type = FFI_TYPE_STRUCT;
    ft->elements = elems;
    return ft;
}

static ffi_type *ct_ffi_type_for_stg(ct_stginfo *stg)
{
    if (!stg) return &ffi_type_pointer;
    switch (stg->kind) {
    case CT_KIND_SIMPLE:
        return ct_ffi_type_for_simple(stg);
    case CT_KIND_POINTER:
    case CT_KIND_FUNCPTR:
    case CT_KIND_ARRAY:
        return &ffi_type_pointer;
    case CT_KIND_UNION:
        if (stg->ffi_t) return stg->ffi_t;
        rt_lock_acquire(&ct_lock);
        if (!stg->ffi_t) stg->ffi_t = ct_ffi_make_opaque_struct(stg->size, stg->align);
        rt_lock_release(&ct_lock);
        return stg->ffi_t;
    case CT_KIND_STRUCT: {
        if (stg->ffi_t) return stg->ffi_t;
        rt_lock_acquire(&ct_lock);
        if (!stg->ffi_t) {
            int use_opaque = (stg->pack > 0);
            size_t total = 0;
            for (int64_t i = 0; i < stg->nfields && !use_opaque; i++) {
                if (stg->fields[i].is_bitfield) { use_opaque = 1; break; }
                ct_stginfo *fstg = ct_stg_of(stg->fields[i].ctype);
                total += ct_ffi_count_flat_elems(fstg);
            }
            if (use_opaque || total == 0) {
                stg->ffi_t = ct_ffi_make_opaque_struct(stg->size, stg->align);
            } else {
                ffi_type *ft = (ffi_type *)malloc(sizeof(ffi_type));
                ffi_type **elems = (ffi_type **)malloc((total + 1u) * sizeof(ffi_type *));
                if (!ft || !elems) { rt_lock_release(&ct_lock); rt_fail("MemoryError", "out of memory"); }
                size_t pos = 0;
                for (int64_t i = 0; i < stg->nfields; i++) {
                    ct_stginfo *fstg = ct_stg_of(stg->fields[i].ctype);
                    ct_ffi_fill_flat_elems(fstg, elems, &pos);
                }
                elems[pos] = NULL;
                ft->size = 0;
                ft->alignment = 0;
                ft->type = FFI_TYPE_STRUCT;
                ft->elements = elems;
                stg->ffi_t = ft;
            }
        }
        rt_lock_release(&ct_lock);
        return stg->ffi_t;
    }
    default:
        return &ffi_type_pointer;
    }
}

static int ct_is_small_int_simple(const ct_stginfo *stg, int *is_signed_out)
{
    if (!stg || stg->kind != CT_KIND_SIMPLE || stg->typecode[1] != '\0') return 0;
    switch (stg->typecode[0]) {
    case '?': *is_signed_out = 0; return sizeof(_Bool) < sizeof(ffi_arg);
    case 'c': *is_signed_out = 1; return sizeof(signed char) < sizeof(ffi_arg);
    case 'b': *is_signed_out = 1; return sizeof(signed char) < sizeof(ffi_arg);
    case 'B': *is_signed_out = 0; return sizeof(unsigned char) < sizeof(ffi_arg);
    case 'h': *is_signed_out = 1; return sizeof(short) < sizeof(ffi_arg);
    case 'H': *is_signed_out = 0; return sizeof(unsigned short) < sizeof(ffi_arg);
    case 'i': *is_signed_out = 1; return sizeof(int) < sizeof(ffi_arg);
    case 'I': *is_signed_out = 0; return sizeof(unsigned int) < sizeof(ffi_arg);
    case 'u': *is_signed_out = (sizeof(wchar_t) == 4); return sizeof(wchar_t) < sizeof(ffi_arg);
    default: return 0;
    }
}

static rt_val ct_ffi_ret_to_py(rt_val restype, const unsigned char *ret_buf)
{
    if (rt_val_is_none(restype)) return rt_val_none();
    if (rt_val_is_class(restype)) {
        rt_class *cls = rt_val_class_ptr(restype);
        ct_stginfo *stg = ct_stg_of(cls);
        if (stg) {
            unsigned char unpacked[64];
            const unsigned char *src = ret_buf;
            int is_signed = 0;
            if (ct_is_small_int_simple(stg, &is_signed)) {
                memset(unpacked, 0, sizeof unpacked);
                if (is_signed) {
                    ffi_sarg sv = 0;
                    memcpy(&sv, ret_buf, sizeof sv);
                    switch (stg->typecode[0]) {
                    case 'c': case 'b': { signed char v = (signed char)sv; memcpy(unpacked, &v, sizeof v); break; }
                    case 'h': { short v = (short)sv; memcpy(unpacked, &v, sizeof v); break; }
                    case 'i': { int v = (int)sv; memcpy(unpacked, &v, sizeof v); break; }
                    case 'u': { wchar_t v = (wchar_t)sv; memcpy(unpacked, &v, sizeof v); break; }
                    default: break;
                    }
                } else {
                    ffi_arg uv = 0;
                    memcpy(&uv, ret_buf, sizeof uv);
                    switch (stg->typecode[0]) {
                    case '?': { _Bool v = (uv != 0); memcpy(unpacked, &v, sizeof v); break; }
                    case 'B': { unsigned char v = (unsigned char)uv; memcpy(unpacked, &v, sizeof v); break; }
                    case 'H': { unsigned short v = (unsigned short)uv; memcpy(unpacked, &v, sizeof v); break; }
                    case 'I': { unsigned int v = (unsigned int)uv; memcpy(unpacked, &v, sizeof v); break; }
                    case 'u': { wchar_t v = (wchar_t)uv; memcpy(unpacked, &v, sizeof v); break; }
                    default: break;
                    }
                }
                src = unpacked;
            }
            if (stg->kind == CT_KIND_SIMPLE && stg->direct_simple) {
                return ct_simple_read(stg, src);
            }
            rt_cdata *res = ct_cdata_alloc(cls, NULL, stg->size, rt_val_none());
            if (stg->size > 0) memcpy(res->b_ptr, src, (size_t)stg->size);
            if (stg->kind == CT_KIND_FUNCPTR) {
                uintptr_t fp = 0;
                memcpy(&fp, src, sizeof fp);
                res->fn_addr = fp;
            }
            return rt_val_obj(&res->hdr);
        }
    }
    /* Non-ctypes callable restype: CPython converts raw c_int return and calls restype(res). */
    ffi_sarg sv = 0;
    memcpy(&sv, ret_buf, sizeof sv);
    rt_val iv = rt_val_int((int64_t)(int)sv);
    return rt_val_call(restype, &iv, 1);
}

static void ct_ffi_py_to_ret(rt_class *ret_cls, rt_val py_ret, void *ret_buf)
{
    if (!ret_cls) return;
    ct_stginfo *stg = ct_stg_of(ret_cls);
    if (!stg) return;
    unsigned char tmp[64];
    unsigned char *dst = (stg->size <= (int64_t)sizeof tmp) ? tmp : (unsigned char *)ret_buf;
    if (dst == tmp) memset(tmp, 0, sizeof tmp);
    ct_write_cdata_val(ret_cls, dst, rt_val_none(), py_ret);
    int is_signed = 0;
    if (ct_is_small_int_simple(stg, &is_signed)) {
        if (is_signed) {
            ffi_sarg sv = 0;
            switch (stg->typecode[0]) {
            case 'c': case 'b': { signed char v; memcpy(&v, dst, sizeof v); sv = (ffi_sarg)v; break; }
            case 'h': { short v; memcpy(&v, dst, sizeof v); sv = (ffi_sarg)v; break; }
            case 'i': { int v; memcpy(&v, dst, sizeof v); sv = (ffi_sarg)v; break; }
            case 'u': { wchar_t v; memcpy(&v, dst, sizeof v); sv = (ffi_sarg)v; break; }
            default: break;
            }
            memcpy(ret_buf, &sv, sizeof sv);
        } else {
            ffi_arg uv = 0;
            switch (stg->typecode[0]) {
            case '?': { _Bool v; memcpy(&v, dst, sizeof v); uv = (ffi_arg)(v != 0); break; }
            case 'B': { unsigned char v; memcpy(&v, dst, sizeof v); uv = (ffi_arg)v; break; }
            case 'H': { unsigned short v; memcpy(&v, dst, sizeof v); uv = (ffi_arg)v; break; }
            case 'I': { unsigned int v; memcpy(&v, dst, sizeof v); uv = (ffi_arg)v; break; }
            case 'u': { wchar_t v; memcpy(&v, dst, sizeof v); uv = (ffi_arg)v; break; }
            default: break;
            }
            memcpy(ret_buf, &uv, sizeof uv);
        }
        return;
    }
    if (dst == tmp && stg->size > 0) {
        memcpy(ret_buf, tmp, (size_t)stg->size);
    }
}

static void ct_closure_trampoline(ffi_cif *cif, void *ret, void **args, void *userdata)
{
    (void)cif;
    ct_closure_rec *rec = (ct_closure_rec *)userdata;
    rt_val py_args_stack[16];
    rt_val *py_args = (rec->nargs <= 16) ? py_args_stack : (rt_val *)rt_alloc((size_t)rec->nargs * sizeof(rt_val));
    for (int i = 0; i < rec->nargs; i++) {
        rt_class *ac = rec->arg_classes[i];
        ct_stginfo *astg = ct_stg_of(ac);
        if (astg && astg->kind == CT_KIND_SIMPLE && astg->direct_simple) {
            py_args[i] = ct_simple_read(astg, (const unsigned char *)args[i]);
        } else if (astg) {
            rt_cdata *cd = ct_cdata_alloc(ac, NULL, astg->size, rt_val_none());
            if (astg->size > 0) memcpy(cd->b_ptr, args[i], (size_t)astg->size);
            if (astg->kind == CT_KIND_FUNCPTR) {
                uintptr_t fp = 0;
                memcpy(&fp, args[i], sizeof fp);
                cd->fn_addr = fp;
            }
            py_args[i] = rt_val_obj(&cd->hdr);
        } else {
            py_args[i] = rt_val_none();
        }
    }
    if (rec->flags & CT_FUNCFLAG_USE_ERRNO) {
        ct_errno_val = errno;
    }
    rt_val py_ret = rt_val_call(rec->callable, py_args, (int64_t)rec->nargs);
    if (rec->ret_class) {
        ct_ffi_py_to_ret(rec->ret_class, py_ret, ret);
    }
    if (rec->flags & CT_FUNCFLAG_USE_ERRNO) {
        errno = ct_errno_val;
    }
}

typedef struct ct_arg_slot {
    union {
        int64_t i64;
        uint64_t u64;
        int i32;
        double f64;
        float f32;
        void *ptr;
        unsigned char bytes[64];
    } u;
    rt_val keep;
} ct_arg_slot;

static void ct_ffi_prepare_arg(rt_val arg, rt_val expected_type, int is_vararg,
                               ffi_type **ft_out, void **vp_out, ct_arg_slot *slot)
{
    slot->keep = arg;
    if (!rt_val_is_dummy(expected_type) && !rt_val_is_none(expected_type)) {
        /* Convert using expected_type.from_param(arg) when available */
        rt_val conv = arg;
        if (rt_val_is_class(expected_type)) {
            rt_class *ec = rt_val_class_ptr(expected_type);
            ct_stginfo *estg = ct_stg_of(ec);
            if (estg && estg->kind == CT_KIND_FUNCPTR && rt_val_is_none(arg)) {
                slot->u.ptr = NULL;
                *ft_out = &ffi_type_pointer;
                *vp_out = &slot->u.ptr;
                return;
            }
            if (estg && estg->kind == CT_KIND_SIMPLE && estg->typecode[1] == '\0' && estg->typecode[0] == 'P') {
                slot->u.ptr = ct_arg_as_ptr(arg);
                *ft_out = &ffi_type_pointer;
                *vp_out = &slot->u.ptr;
                return;
            }
            if (estg && estg->kind == CT_KIND_SIMPLE && estg->typecode[1] == '\0' && estg->typecode[0] == 'z') {
                if (rt_val_is_none(arg)) {
                    slot->u.ptr = NULL;
                } else if (rt_val_is_bytes(arg) || rt_val_is_bytearray(arg)) {
                    rt_bytes *b = rt_val_bytes_ptr(arg);
                    char *nb = rt_alloc((size_t)b->len + 1u);
                    if (b->len > 0) memcpy(nb, b->p, (size_t)b->len);
                    nb[b->len] = '\0';
                    slot->u.ptr = nb;
                } else if (rt_val_is_int(arg) || rt_val_is_bool(arg) || rt_val_is_big(arg)) {
                    slot->u.ptr = (void *)(uintptr_t)ct_to_u64_wrap(arg);
                } else {
                    slot->u.ptr = ct_arg_as_ptr(arg);
                }
                *ft_out = &ffi_type_pointer;
                *vp_out = &slot->u.ptr;
                return;
            }
            rt_val fp_args[2] = { expected_type, arg };
            conv = ct_meta_from_param(fp_args, 2);
            slot->keep = conv;
            if (rt_val_is_obj(conv) && rt_val_obj_ptr(conv)->cls == &ct_carg_class) {
                slot->u.ptr = (void *)((rt_carg *)rt_val_obj_ptr(conv))->ptr;
                *ft_out = &ffi_type_pointer;
                *vp_out = &slot->u.ptr;
                return;
            }
            if (ct_is_cdata_obj(conv)) {
                rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(conv);
                ct_stginfo *cstg = ct_stg_of(cd->hdr.cls);
                if (cstg && cstg->kind == CT_KIND_ARRAY) {
                    slot->u.ptr = (void *)cd->b_ptr;
                    *ft_out = &ffi_type_pointer;
                    *vp_out = &slot->u.ptr;
                    return;
                }
                if (cstg && cstg->kind == CT_KIND_FUNCPTR) {
                    slot->u.ptr = (void *)cd->fn_addr;
                    *ft_out = &ffi_type_pointer;
                    *vp_out = &slot->u.ptr;
                    return;
                }
                *ft_out = ct_ffi_type_for_stg(estg ? estg : cstg);
                *vp_out = (void *)cd->b_ptr;
                return;
            }
        } else {
            rt_val fp = rt_val_getattr_default(expected_type, rt_name_c("from_param"), rt_val_dummy());
            if (!rt_val_is_dummy(fp)) {
                conv = rt_val_call(fp, &arg, 1);
                slot->keep = conv;
            }
        }
        arg = conv;
    }

    /* Untyped / vararg / converted-from_param value */
    if (rt_val_is_obj(arg) && !ct_is_cdata_obj(arg) && rt_val_obj_ptr(arg)->cls != &ct_carg_class) {
        rt_val ap;
        if (rt_obj_extra_get(rt_val_obj_ptr(arg), rt_name_c("_as_parameter_"), &ap)) {
            ct_ffi_prepare_arg(ap, rt_val_dummy(), is_vararg, ft_out, vp_out, slot);
            return;
        }
    }
    if (rt_val_is_none(arg)) {
        slot->u.ptr = NULL;
        *ft_out = &ffi_type_pointer;
        *vp_out = &slot->u.ptr;
        return;
    }
    if (rt_val_is_int(arg) || rt_val_is_bool(arg) || rt_val_is_big(arg)) {
        slot->u.i32 = (int)ct_to_i64(arg);
        *ft_out = &ffi_type_sint;
        *vp_out = &slot->u.i32;
        return;
    }
    if (rt_val_is_float(arg)) {
        slot->u.f64 = ct_to_double(arg);
        *ft_out = &ffi_type_double;
        *vp_out = &slot->u.f64;
        return;
    }
    if (rt_val_is_bytes(arg) || rt_val_is_bytearray(arg)) {
        rt_bytes *b = rt_val_bytes_ptr(arg);
        char *nb = rt_alloc((size_t)b->len + 1u);
        if (b->len > 0) memcpy(nb, b->p, (size_t)b->len);
        nb[b->len] = '\0';
        slot->u.ptr = nb;
        *ft_out = &ffi_type_pointer;
        *vp_out = &slot->u.ptr;
        return;
    }
    if (rt_val_is_str(arg)) {
        const rt_str *s = rt_val_str_ptr(arg);
        int64_t wlen = ct_str_to_wchars(*s, NULL, 0);
        wchar_t *wb = (wchar_t *)rt_alloc((size_t)(wlen + 1) * sizeof(wchar_t));
        ct_str_to_wchars(*s, wb, wlen);
        wb[wlen] = (wchar_t)0;
        slot->u.ptr = wb;
        *ft_out = &ffi_type_pointer;
        *vp_out = &slot->u.ptr;
        return;
    }
    if (rt_val_is_obj(arg) && rt_val_obj_ptr(arg)->cls == &ct_carg_class) {
        slot->u.ptr = (void *)((rt_carg *)rt_val_obj_ptr(arg))->ptr;
        *ft_out = &ffi_type_pointer;
        *vp_out = &slot->u.ptr;
        return;
    }
    if (ct_is_cdata_obj(arg)) {
        rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(arg);
        ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
        if (stg && stg->kind == CT_KIND_ARRAY) {
            slot->u.ptr = (void *)cd->b_ptr;
            *ft_out = &ffi_type_pointer;
            *vp_out = &slot->u.ptr;
            return;
        }
        if (stg && stg->kind == CT_KIND_FUNCPTR) {
            slot->u.ptr = (void *)cd->fn_addr;
            *ft_out = &ffi_type_pointer;
            *vp_out = &slot->u.ptr;
            return;
        }
        if (is_vararg && stg && stg->kind == CT_KIND_SIMPLE && stg->typecode[1] == '\0') {
            /* C default argument promotions for variadic arguments */
            if (stg->typecode[0] == 'f') {
                float fv; memcpy(&fv, cd->b_ptr, sizeof fv);
                slot->u.f64 = (double)fv;
                *ft_out = &ffi_type_double;
                *vp_out = &slot->u.f64;
                return;
            }
            if (stg->typecode[0] == 'b' || stg->typecode[0] == 'B' || stg->typecode[0] == 'h' ||
                stg->typecode[0] == 'H' || stg->typecode[0] == 'c' || stg->typecode[0] == '?') {
                rt_val pv = ct_simple_read(stg, cd->b_ptr);
                slot->u.i32 = (int)ct_to_i64(pv);
                *ft_out = &ffi_type_sint;
                *vp_out = &slot->u.i32;
                return;
            }
        }
        *ft_out = ct_ffi_type_for_stg(stg);
        *vp_out = (void *)cd->b_ptr;
        return;
    }
    rt_fail_fmt("TypeError", "Don't know how to convert parameter of type %s", tag_name(arg));
}

/* ---------- PyCFuncPtrType & CFuncPtr ---------- */

static rt_val ct_funcptr_meta_new(rt_val *a, int64_t n)
{
    if (n != 4) rt_fail_fmt("TypeError", "PyCFuncPtrType.__new__() takes 3 arguments (%lld given)", (long long)(n - 1));
    rt_val cls_v = ct_call_type_new(a[0], a[1], a[2], a[3]);
    rt_class *cls = rt_val_class_ptr(cls_v);

    ct_stginfo *stg = ct_stg_alloc(CT_KIND_FUNCPTR);
    stg->size = (int64_t)sizeof(void *);
    stg->align = (int64_t)_Alignof(void *);
    stg->length = 1;
    rt_val fv = rt_val_getattr_default(cls_v, rt_name_c("_flags_"), rt_val_int(CT_FUNCFLAG_CDECL));
    if (rt_val_is_int(fv) || rt_val_is_bool(fv)) stg->flags = ct_to_i64(fv);
    stg->restype = rt_val_getattr_default(cls_v, rt_name_c("_restype_"), rt_val_none());
    stg->argtypes = rt_val_getattr_default(cls_v, rt_name_c("_argtypes_"), rt_val_none());
    ct_stg_put(cls, stg);
    return cls_v;
}

static rt_val ct_funcptr_new(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_class(a[0])) rt_fail("TypeError", "CFuncPtr.__new__ requires a type");
    rt_class *cls = rt_val_class_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cls);
    if (!stg || stg->kind != CT_KIND_FUNCPTR) rt_fail("TypeError", "abstract class");
    rt_cdata *cd = ct_cdata_alloc(cls, NULL, stg->size, rt_val_none());
    return rt_val_obj(&cd->hdr);
}

static rt_val ct_funcptr_init(rt_val *a, int64_t n)
{
    if (n < 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected CFuncPtr instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    if (n == 1) return rt_val_none();
    rt_val spec = a[1];
    if (rt_val_is_int(spec) || rt_val_is_bool(spec) || rt_val_is_big(spec)) {
        uintptr_t addr = (uintptr_t)ct_to_u64_wrap(spec);
        cd->fn_addr = addr;
        memcpy(cd->b_ptr, &addr, sizeof addr);
        return rt_val_none();
    }
    if (rt_val_is_tuple(spec)) {
        rt_tuple *tup = rt_val_tuple_ptr(spec);
        if (tup->len != 2) rt_fail("TypeError", "tuple must have 2 elements (name, dll)");
        rt_val name_v = tup->items[0];
        rt_val dll_v = tup->items[1];
        rt_val hval = rt_val_getattr(dll_v, rt_name_c("_handle"));
        void *handle = (void *)(uintptr_t)ct_to_u64_wrap(hval);
        const char *sym_name = ct_extract_cstr_name(name_v, "function name");
        void *sym = dlsym(handle, sym_name);
        if (!sym) {
            const char *err = dlerror();
            if (err) rt_fail("AttributeError", err);
            rt_fail_fmt("AttributeError", "function '%s' not found", sym_name);
        }
        cd->fn_addr = (uintptr_t)sym;
        memcpy(cd->b_ptr, &cd->fn_addr, sizeof cd->fn_addr);
        ct_keep_ref(a[0], dll_v);
        return rt_val_none();
    }
    if (rt_val_is_func(spec) || rt_val_is_bound(spec) || rt_val_is_class(spec) || rt_val_is_obj(spec)) {
        cd->fn_callable = spec;
        ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
        if (stg) {
            int nargs = 0;
            rt_class **arg_classes = NULL;
            ffi_type **arg_ffis = NULL;
            if (rt_val_is_tuple(stg->argtypes) || rt_val_is_list(stg->argtypes)) {
                rt_iter it = rt_val_iter(stg->argtypes);
                rt_val tmp_list = rt_iter_collect(it);
                rt_list *lst = rt_val_list_ptr(tmp_list);
                nargs = (int)lst->len;
                if (nargs > 0) {
                    arg_classes = (rt_class **)malloc((size_t)nargs * sizeof(rt_class *));
                    arg_ffis = (ffi_type **)malloc((size_t)nargs * sizeof(ffi_type *));
                    if (!arg_classes || !arg_ffis) rt_fail("MemoryError", "out of memory");
                    for (int i = 0; i < nargs; i++) {
                        rt_val av = rt_list_item(lst, i);
                        if (!rt_val_is_class(av)) rt_fail("TypeError", "argtypes items must be ctypes types");
                        arg_classes[i] = rt_val_class_ptr(av);
                        arg_ffis[i] = ct_ffi_type_for_stg(ct_stg_of(arg_classes[i]));
                    }
                }
            }
            rt_class *ret_class = NULL;
            ffi_type *ret_ffi = &ffi_type_void;
            if (!rt_val_is_none(stg->restype) && rt_val_is_class(stg->restype)) {
                ret_class = rt_val_class_ptr(stg->restype);
                ret_ffi = ct_ffi_type_for_stg(ct_stg_of(ret_class));
            }
            ct_closure_rec *rec = (ct_closure_rec *)rt_alloc(sizeof(ct_closure_rec));
            memset(rec, 0, sizeof *rec);
            rec->arg_ffis = arg_ffis;
            rec->ret_ffi = ret_ffi;
            rec->arg_classes = arg_classes;
            rec->ret_class = ret_class;
            rec->nargs = nargs;
            rec->flags = (int)stg->flags;
            rec->callable = spec;
            rec->restype = stg->restype;
            if (ffi_prep_cif(&rec->cif, FFI_DEFAULT_ABI, (unsigned)nargs, ret_ffi, arg_ffis) != FFI_OK) {
                rt_fail("RuntimeError", "ffi_prep_cif failed for ctypes callback");
            }
            void *code_ptr = NULL;
            rec->closure = (ffi_closure *)ffi_closure_alloc(sizeof(ffi_closure), &code_ptr);
            if (!rec->closure) rt_fail("MemoryError", "ffi_closure_alloc failed");
            rec->code_ptr = code_ptr;
            if (ffi_prep_closure_loc(rec->closure, &rec->cif, ct_closure_trampoline, rec, code_ptr) != FFI_OK) {
                ffi_closure_free(rec->closure);
                rt_fail("RuntimeError", "ffi_prep_closure_loc failed for ctypes callback");
            }
            ct_ensure_roots();
            rt_lock_acquire(&ct_lock);
            if (ct_closures_len == ct_closures_cap) {
                size_t nc = ct_closures_cap ? ct_closures_cap * 2u : 16u;
                ct_closure_rec **nt = (ct_closure_rec **)rt_alloc(nc * sizeof(ct_closure_rec *));
                if (ct_closures_len > 0) memcpy(nt, ct_closures, ct_closures_len * sizeof(ct_closure_rec *));
                ct_closures = nt;
                ct_closures_cap = nc;
            }
            ct_closures[ct_closures_len++] = rec;
            rt_lock_release(&ct_lock);
            cd->fn_addr = (uintptr_t)code_ptr;
            memcpy(cd->b_ptr, &cd->fn_addr, sizeof cd->fn_addr);
        }
        return rt_val_none();
    }
    rt_fail("TypeError", "argument must be callable, integer address, or (name, dll) tuple");
}

static rt_val ct_funcptr_call(rt_val *a, int64_t n)
{
    (void)n;
    if (!ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected CFuncPtr instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    rt_tuple *pos = (rt_val_is_tuple(a[1])) ? rt_val_tuple_ptr(a[1]) : NULL;
    int64_t nargs = pos ? pos->len : 0;
    rt_val *args = pos ? pos->items : NULL;

    if (cd->fn_addr == (uintptr_t)&ct_sentinel_memmove) {
        if (nargs != 3) rt_fail_fmt("TypeError", "memmove() takes exactly 3 arguments (%lld given)", (long long)nargs);
        void *dst = ct_arg_as_ptr(args[0]);
        const void *src = ct_arg_as_ptr(args[1]);
        uint64_t cnt = ct_to_u64_strict(args[2]);
        if (cnt > 0) memmove(dst, src, (size_t)cnt);
        if (!dst) return rt_val_none();
        return ct_u64_val((uint64_t)(uintptr_t)dst);
    }
    if (cd->fn_addr == (uintptr_t)&ct_sentinel_memset) {
        if (nargs != 3) rt_fail_fmt("TypeError", "memset() takes exactly 3 arguments (%lld given)", (long long)nargs);
        void *dst = ct_arg_as_ptr(args[0]);
        int ch = (int)ct_to_i64(args[1]);
        uint64_t cnt = ct_to_u64_strict(args[2]);
        if (cnt > 0) memset(dst, ch, (size_t)cnt);
        if (!dst) return rt_val_none();
        return ct_u64_val((uint64_t)(uintptr_t)dst);
    }
    if (cd->fn_addr == (uintptr_t)&ct_sentinel_cast) {
        if (nargs != 3) rt_fail("TypeError", "cast() takes exactly 2 arguments");
        if (!rt_val_is_class(args[2])) rt_fail("TypeError", "cast() argument 2 must be a pointer type");
        rt_class *typ = rt_val_class_ptr(args[2]);
        ct_stginfo *tstg = ct_stg_of(typ);
        int is_ptr_type = tstg && (tstg->kind == CT_KIND_POINTER || tstg->kind == CT_KIND_FUNCPTR ||
            (tstg->kind == CT_KIND_SIMPLE && tstg->typecode[1] == '\0' &&
             (tstg->typecode[0] == 'P' || tstg->typecode[0] == 'z' || tstg->typecode[0] == 'Z')));
        if (!is_ptr_type) rt_fail_fmt("TypeError", "cast() argument 2 must be a pointer type, not %s", typ->name);
        void *p = ct_arg_as_ptr(args[0]);
        rt_cdata *res = ct_cdata_alloc(typ, NULL, tstg->size, rt_val_none());
        memcpy(res->b_ptr, &p, sizeof p);
        if (tstg->kind == CT_KIND_FUNCPTR) res->fn_addr = (uintptr_t)p;
        rt_val rv = rt_val_obj(&res->hdr);
        ct_keep_ref(rv, args[1]);
        return rv;
    }
    if (cd->fn_addr == (uintptr_t)&ct_sentinel_string_at) {
        if (nargs < 1 || nargs > 2) rt_fail("TypeError", "string_at() takes 1 or 2 arguments");
        const char *p = (const char *)ct_arg_as_ptr(args[0]);
        int64_t sz = (nargs >= 2) ? ct_to_i64(args[1]) : -1;
        if (sz == 0) return rt_bytes_from("", 0);
        if (!p) rt_fail("ValueError", "NULL pointer access");
        if (sz < 0) sz = (int64_t)strlen(p);
        return rt_bytes_from(p, sz);
    }
    if (cd->fn_addr == (uintptr_t)&ct_sentinel_wstring_at) {
        if (nargs < 1 || nargs > 2) rt_fail("TypeError", "wstring_at() takes 1 or 2 arguments");
        const wchar_t *p = (const wchar_t *)ct_arg_as_ptr(args[0]);
        int64_t sz = (nargs >= 2) ? ct_to_i64(args[1]) : -1;
        if (sz == 0) return sys_cstr("");
        if (!p) rt_fail("ValueError", "NULL pointer access");
        if (sz < 0) {
            sz = 0;
            while (p[sz] != (wchar_t)0) sz++;
        }
        return rt_val_str(ct_wchars_to_str(p, sz));
    }
    if (cd->fn_addr == (uintptr_t)&ct_sentinel_memoryview_at) {
        if (nargs < 2 || nargs > 3) rt_fail("TypeError", "memoryview_at() takes 2 or 3 arguments");
        unsigned char *p = (unsigned char *)ct_arg_as_ptr(args[0]);
        int64_t sz = ct_to_i64(args[1]);
        int ro = (nargs >= 3 && rt_val_truthy(args[2])) ? 1 : 0;
        if (sz < 0) rt_fail("ValueError", "size must be non-negative");
        if (!p && sz > 0) rt_fail("ValueError", "NULL pointer access");
        if (!rt_bytes_ops) (void)rt_bytes_from("", 0);
        rt_bytes *mv = rt_alloc(sizeof *mv);
        mv->p = p ? p : (unsigned char *)"";
        mv->len = sz;
        mv->cap = sz;
        mv->ro = ro;
        mv->stride = 1;
        return by_val(RT_T_MEMVIEW, mv);
    }

    if (cd->fn_addr == 0) {
        if (!rt_val_is_none(cd->fn_callable)) {
            return rt_val_call(cd->fn_callable, args, nargs);
        }
        rt_fail("ValueError", "NULL function pointer");
    }

    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    rt_val restype = !rt_val_is_dummy(cd->fn_restype) ? cd->fn_restype : (stg ? stg->restype : rt_val_none());
    rt_val argtypes = !rt_val_is_dummy(cd->fn_argtypes) ? cd->fn_argtypes : (stg ? stg->argtypes : rt_val_none());
    int64_t flags = stg ? stg->flags : CT_FUNCFLAG_CDECL;

    int64_t nfixed = -1;
    rt_list *argtype_list = NULL;
    if (!rt_val_is_none(argtypes) && !rt_val_is_dummy(argtypes)) {
        rt_iter it = rt_val_iter(argtypes);
        rt_val col = rt_iter_collect(it);
        argtype_list = rt_val_list_ptr(col);
        nfixed = argtype_list->len;
        if (nargs < nfixed) {
            rt_fail_fmt("TypeError", "this function takes at least %lld arguments (%lld given)",
                        (long long)nfixed, (long long)nargs);
        }
    }
    if (nargs > CT_MAX_ARGCOUNT) {
        rt_fail("TypeError", "too many arguments for ctypes call");
    }

    ffi_type *arg_ffis_stack[16];
    void *arg_ptrs_stack[16];
    ct_arg_slot slots_stack[16];
    ffi_type **arg_ffis = (nargs <= 16) ? arg_ffis_stack : (ffi_type **)rt_alloc((size_t)nargs * sizeof(ffi_type *));
    void **arg_ptrs = (nargs <= 16) ? arg_ptrs_stack : (void **)rt_alloc((size_t)nargs * sizeof(void *));
    ct_arg_slot *slots = (nargs <= 16) ? slots_stack : (ct_arg_slot *)rt_alloc((size_t)nargs * sizeof(ct_arg_slot));

    for (int64_t i = 0; i < nargs; i++) {
        rt_val expected = (argtype_list && i < nfixed) ? rt_list_item(argtype_list, i) : rt_val_dummy();
        int is_va = (argtype_list && i >= nfixed) ? 1 : 0;
        ct_ffi_prepare_arg(args[i], expected, is_va, &arg_ffis[i], &arg_ptrs[i], &slots[i]);
    }

    ffi_type *ret_ffi = &ffi_type_void;
    int64_t ret_sz = (int64_t)sizeof(ffi_arg);
    if (!rt_val_is_none(restype)) {
        if (rt_val_is_class(restype)) {
            ct_stginfo *rstg = ct_stg_of(rt_val_class_ptr(restype));
            if (rstg) {
                ret_ffi = ct_ffi_type_for_stg(rstg);
                if (rstg->size > ret_sz) ret_sz = rstg->size;
            } else {
                ret_ffi = &ffi_type_sint;
            }
        } else {
            ret_ffi = &ffi_type_sint;
        }
    }

    ffi_cif cif;
    ffi_status st;
    if (argtype_list && nargs > nfixed) {
        st = ffi_prep_cif_var(&cif, FFI_DEFAULT_ABI, (unsigned)nfixed, (unsigned)nargs, ret_ffi, arg_ffis);
    } else {
        st = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, (unsigned)nargs, ret_ffi, arg_ffis);
    }
    if (st != FFI_OK) rt_fail("RuntimeError", "ffi_prep_cif failed");

    union {
        ffi_arg a;
        long double ld;
        unsigned char b[64];
    } ret_stack;
    unsigned char *ret_buf = (ret_sz <= (int64_t)sizeof ret_stack) ? ret_stack.b : (unsigned char *)rt_alloc((size_t)ret_sz);
    memset(ret_buf, 0, (size_t)ret_sz);

    void (*fn_ptr)(void) = NULL;
    void *raw_addr = (void *)cd->fn_addr;
    memcpy(&fn_ptr, &raw_addr, sizeof fn_ptr);

    int saved_errno = 0;
    if (flags & CT_FUNCFLAG_USE_ERRNO) {
        errno = ct_errno_val;
    }
    rt_gc_detach_guard dg;
    rt_gc_detach_enter(&dg);
    ffi_call(&cif, fn_ptr, ret_buf, arg_ptrs);
    saved_errno = errno;
    rt_gc_detach_leave(&dg);
    if (flags & CT_FUNCFLAG_USE_ERRNO) {
        ct_errno_val = saved_errno;
    }

    rt_val result = ct_ffi_ret_to_py(restype, ret_buf);
    if (!rt_val_is_none(cd->fn_errcheck) && !rt_val_is_dummy(cd->fn_errcheck)) {
        rt_val ec_args[3] = { result, a[0], a[1] };
        result = rt_val_call(cd->fn_errcheck, ec_args, 3);
    }
    return result;
}

static rt_val ct_funcptr_bool(rt_val *a, int64_t n)
{
    if (n != 1 || !ct_is_cdata_obj(a[0])) rt_fail("TypeError", "expected CFuncPtr instance");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    return rt_val_bool(cd->fn_addr != 0 || !rt_val_is_none(cd->fn_callable));
}

static rt_val ct_funcptr_get_restype(rt_val *a, int64_t n)
{
    (void)n;
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    if (!rt_val_is_dummy(cd->fn_restype)) return cd->fn_restype;
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    return stg ? stg->restype : rt_val_none();
}

static rt_val ct_funcptr_set_restype(rt_val *a, int64_t n)
{
    (void)n;
    ((rt_cdata *)rt_val_obj_ptr(a[0]))->fn_restype = a[1];
    return rt_val_none();
}

static rt_val ct_funcptr_get_argtypes(rt_val *a, int64_t n)
{
    (void)n;
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    if (!rt_val_is_dummy(cd->fn_argtypes)) return cd->fn_argtypes;
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    return stg ? stg->argtypes : rt_val_none();
}

static rt_val ct_funcptr_set_argtypes(rt_val *a, int64_t n)
{
    (void)n;
    ((rt_cdata *)rt_val_obj_ptr(a[0]))->fn_argtypes = a[1];
    return rt_val_none();
}

static rt_val ct_funcptr_get_errcheck(rt_val *a, int64_t n)
{
    (void)n;
    return ((rt_cdata *)rt_val_obj_ptr(a[0]))->fn_errcheck;
}

static rt_val ct_funcptr_set_errcheck(rt_val *a, int64_t n)
{
    (void)n;
    ((rt_cdata *)rt_val_obj_ptr(a[0]))->fn_errcheck = a[1];
    return rt_val_none();
}

/* ---------- CArgObject (byref) ---------- */

static rt_val ct_carg_obj(rt_val *a, int64_t n)
{
    (void)n;
    return ((rt_carg *)rt_val_obj_ptr(a[0]))->obj;
}

static rt_val ct_carg_repr(rt_val *a, int64_t n)
{
    (void)n;
    rt_carg *ca = (rt_carg *)rt_val_obj_ptr(a[0]);
    char buf[128];
    snprintf(buf, sizeof buf, "<cparam 'P' (%p)>", (const void *)ca->ptr);
    return sys_cstr(buf);
}

/* ---------- Module-level functions ---------- */

static rt_val ct_fn_sizeof(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "sizeof() takes exactly one argument (%lld given)", (long long)n);
    if (rt_val_is_class(a[0])) {
        ct_stginfo *stg = ct_stg_of(rt_val_class_ptr(a[0]));
        if (!stg) rt_fail("TypeError", "this type has no size");
        return rt_val_int(stg->size);
    }
    if (ct_is_cdata_obj(a[0])) {
        return rt_val_int(((rt_cdata *)rt_val_obj_ptr(a[0]))->b_size);
    }
    rt_fail("TypeError", "this type has no size");
}

static rt_val ct_fn_alignment(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "alignment() takes exactly one argument (%lld given)", (long long)n);
    rt_class *cls = NULL;
    if (rt_val_is_class(a[0])) cls = rt_val_class_ptr(a[0]);
    else if (ct_is_cdata_obj(a[0])) cls = rt_val_obj_ptr(a[0])->cls;
    ct_stginfo *stg = ct_stg_of(cls);
    if (!stg) rt_fail("TypeError", "no alignment info");
    return rt_val_int(stg->align);
}

static rt_val ct_fn_addressof(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "addressof() takes exactly one argument (%lld given)", (long long)n);
    if (!ct_is_cdata_obj(a[0])) rt_fail("TypeError", "invalid type");
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    return ct_u64_val((uint64_t)(uintptr_t)cd->b_ptr);
}

static rt_val ct_fn_byref(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "byref() takes 1 or 2 arguments (%lld given)", (long long)n);
    if (!ct_is_cdata_obj(a[0])) rt_fail_fmt("TypeError", "byref() argument must be a ctypes instance, not '%s'", tag_name(a[0]));
    int64_t off = (n == 2) ? ct_to_i64(a[1]) : 0;
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    rt_carg *ca = (rt_carg *)rt_obj_new(&ct_carg_class, sizeof(rt_carg));
    ca->obj = a[0];
    ca->ptr = cd->b_ptr + off;
    ca->offset = off;
    return rt_val_obj(&ca->hdr);
}

static rt_val ct_fn_resize(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "resize() takes exactly 2 arguments (%lld given)", (long long)n);
    if (!ct_is_cdata_obj(a[0])) rt_fail_fmt("TypeError", "expected ctypes instance instead of %s", tag_name(a[0]));
    int64_t newsz = ct_to_i64(a[1]);
    rt_cdata *cd = (rt_cdata *)rt_val_obj_ptr(a[0]);
    ct_stginfo *stg = ct_stg_of(cd->hdr.cls);
    int64_t minsz = stg ? stg->size : 0;
    if (newsz < minsz) {
        rt_fail_fmt("ValueError", "minimum size is %lld", (long long)minsz);
    }
    if (!cd->b_needsfree) {
        rt_fail("ValueError", "Memory cannot be resized because this object doesn't own it");
    }
    size_t alloc_sz = newsz > 0 ? (size_t)newsz : 1u;
    unsigned char *nb = rt_alloc(alloc_sz);
    memset(nb, 0, alloc_sz);
    int64_t copy_sz = cd->b_size < newsz ? cd->b_size : newsz;
    if (copy_sz > 0) memcpy(nb, cd->b_ptr, (size_t)copy_sz);
    cd->b_ptr = nb;
    cd->b_size = newsz;
    return rt_val_none();
}

static rt_val ct_fn_get_errno(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "get_errno() takes no arguments (%lld given)", (long long)n);
    return rt_val_int(ct_errno_val);
}

static rt_val ct_fn_set_errno(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "set_errno() takes exactly one argument (%lld given)", (long long)n);
    int old = ct_errno_val;
    ct_errno_val = (int)ct_to_i64(a[0]);
    return rt_val_int(old);
}

static rt_val ct_fn_buffer_info(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "buffer_info() takes exactly one argument (%lld given)", (long long)n);
    rt_class *cls = NULL;
    if (rt_val_is_class(a[0])) cls = rt_val_class_ptr(a[0]);
    else if (ct_is_cdata_obj(a[0])) cls = rt_val_obj_ptr(a[0])->cls;
    ct_stginfo *stg = ct_stg_of(cls);
    if (!stg) rt_fail("TypeError", "not a ctypes type or object");

    rt_list *shape = rt_list_new();
    ct_stginfo *cur = stg;
    while (cur && cur->kind == CT_KIND_ARRAY) {
        rt_list_append(shape, rt_val_int(cur->length));
        cur = ct_stg_of(cur->proto);
    }
    const char *fmt = "B";
    if (cur && cur->kind == CT_KIND_SIMPLE) fmt = cur->typecode;
    else if (cur && cur->kind == CT_KIND_POINTER) fmt = "&B";
    char fmt_buf[16];
    if (cur && cur->kind == CT_KIND_SIMPLE) {
        int le = ct_host_little_endian();
        if (cur->swapped) le = !le;
        char tc0 = cur->typecode[0];
        char tc1 = cur->typecode[1];
        if (tc1 == '\0' && tc0 == 'l' && sizeof(long) == 8) tc0 = 'q';
        else if (tc1 == '\0' && tc0 == 'L' && sizeof(unsigned long) == 8) tc0 = 'Q';
        if (tc1 == '\0') {
            fmt_buf[0] = le ? '<' : '>';
            fmt_buf[1] = tc0;
            fmt_buf[2] = '\0';
        } else {
            fmt_buf[0] = le ? '<' : '>';
            fmt_buf[1] = tc0;
            fmt_buf[2] = tc1;
            fmt_buf[3] = '\0';
        }
        fmt = fmt_buf;
    }
    rt_tuple *sh_tup = rt_tuple_new(shape->len);
    for (int64_t i = 0; i < shape->len; i++) sh_tup->items[i] = rt_list_item(shape, i);
    rt_val res[3] = { sys_cstr(fmt), rt_val_int(shape->len), rt_val_tuple(sh_tup) };
    return rt_val_tuple(rt_tuple_from(3, res));
}

#ifdef PATH_MAX
#define CT_PATH_CAP ((size_t)PATH_MAX + 1u)
#else
#define CT_PATH_CAP 4096u
#endif

static int ct_file_exists(const char *path)
{
    if (!path || path[0] == '\0') return 0;
#if defined(__unix__) || defined(__APPLE__)
    return access(path, F_OK) == 0;
#else
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;
    fclose(fp);
    return 1;
#endif
}

static int ct_get_exe_dir(char *out, size_t out_cap)
{
    if (!out || out_cap < 2u) return 0;
#if defined(__APPLE__)
    char stack_raw[CT_PATH_CAP];
    uint32_t sz = (uint32_t)sizeof(stack_raw);
    char *heap_raw = NULL;
    const char *raw = stack_raw;
    if (_NSGetExecutablePath(stack_raw, &sz) != 0) {
        if (sz == 0u) return 0;
        heap_raw = (char *)malloc((size_t)sz + 1u);
        if (!heap_raw) return 0;
        if (_NSGetExecutablePath(heap_raw, &sz) != 0) {
            free(heap_raw);
            return 0;
        }
        heap_raw[sz] = '\0';
        raw = heap_raw;
    }
    char resolved_buf[CT_PATH_CAP];
    const char *use_path = realpath(raw, resolved_buf);
    if (!use_path) use_path = raw;
    const char *slash = strrchr(use_path, '/');
    if (!slash) {
        free(heap_raw);
        return 0;
    }
    size_t dlen = (slash == use_path) ? 1u : (size_t)(slash - use_path);
    if (dlen >= out_cap) {
        free(heap_raw);
        return 0;
    }
    memcpy(out, use_path, dlen);
    out[dlen] = '\0';
    free(heap_raw);
    return 1;
#elif defined(__linux__)
    char buf[CT_PATH_CAP];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1u);
    if (n <= 0) return 0;
    buf[(size_t)n] = '\0';
    const char *slash = strrchr(buf, '/');
    if (!slash) return 0;
    size_t dlen = (slash == buf) ? 1u : (size_t)(slash - buf);
    if (dlen >= out_cap) return 0;
    memcpy(out, buf, dlen);
    out[dlen] = '\0';
    return 1;
#else
    (void)out;
    (void)out_cap;
    return 0;
#endif
}

static char *ct_path_join(const char *dir, const char *rel)
{
    size_t dlen = strlen(dir);
    while (dlen > 1u && dir[dlen - 1u] == '/') dlen--;
    size_t rlen = strlen(rel);
    int need_sep = (dlen == 1u && dir[0] == '/') ? 0 : 1;
    char *out = (char *)rt_alloc_atomic(dlen + (size_t)need_sep + rlen + 1u);
    memcpy(out, dir, dlen);
    if (need_sep) out[dlen] = '/';
    memcpy(out + dlen + (size_t)need_sep, rel, rlen + 1u);
    return out;
}

static char *ct_path_parent(const char *dir)
{
    size_t dlen = strlen(dir);
    while (dlen > 1u && dir[dlen - 1u] == '/') dlen--;
    const char *slash = NULL;
    for (size_t i = dlen; i > 0u; i--) {
        if (dir[i - 1u] == '/') {
            slash = dir + (i - 1u);
            break;
        }
    }
    if (!slash) return ct_path_join(dir, "..");
    size_t plen = (slash == dir) ? 1u : (size_t)(slash - dir);
    char *out = (char *)rt_alloc_atomic(plen + 1u);
    memcpy(out, dir, plen);
    out[plen] = '\0';
    return out;
}

static void *ct_dlopen_with_fallback(const char *path, int mode, const char **out_err)
{
    void *h = dlopen(path, mode);
    if (h) return h;
    const char *raw_err = dlerror();
    char *first_err = NULL;
    if (raw_err) {
        size_t elen = strlen(raw_err);
        first_err = (char *)rt_alloc_atomic(elen + 1u);
        memcpy(first_err, raw_err, elen + 1u);
    }
    if (path && path[0] != '\0' && strchr(path, '/') == NULL) {
        const char *env = getenv("CANOPY_LIB_DIR");
        if (env && env[0] != '\0') {
            const char *p = env;
            while (*p != '\0') {
                const char *colon = strchr(p, ':');
                size_t len = colon ? (size_t)(colon - p) : strlen(p);
                if (len > 0u) {
                    char *dir = (char *)rt_alloc_atomic(len + 1u);
                    memcpy(dir, p, len);
                    dir[len] = '\0';
                    char *cand = ct_path_join(dir, path);
                    if (ct_file_exists(cand)) {
                        h = dlopen(cand, mode);
                        if (h) return h;
                        const char *cand_err = dlerror();
                        if (out_err) *out_err = cand_err ? cand_err : "dlopen failed";
                        return NULL;
                    }
                }
                if (!colon) break;
                p = colon + 1;
            }
        }
        char exe_dir_buf[CT_PATH_CAP];
        if (ct_get_exe_dir(exe_dir_buf, sizeof(exe_dir_buf))) {
            char *parent = ct_path_parent(exe_dir_buf);
            const char *exe_dirs[4];
            exe_dirs[0] = exe_dir_buf;
            exe_dirs[1] = ct_path_join(exe_dir_buf, "lib");
            exe_dirs[2] = ct_path_join(parent, "lib");
            exe_dirs[3] = ct_path_join(parent, "Frameworks");
            for (size_t i = 0u; i < 4u; i++) {
                char *cand = ct_path_join(exe_dirs[i], path);
                if (!ct_file_exists(cand)) continue;
                h = dlopen(cand, mode);
                if (h) return h;
                const char *cand_err = dlerror();
                if (out_err) *out_err = cand_err ? cand_err : "dlopen failed";
                return NULL;
            }
        }
    }
    if (out_err) *out_err = first_err ? first_err : "dlopen failed";
    return NULL;
}

static rt_val ct_fn_dlopen(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "dlopen() takes 1 or 2 arguments (%lld given)", (long long)n);
    int mode = (n >= 2) ? (int)ct_to_i64(a[1]) : CT_RTLD_LOCAL;
    if ((mode & (RTLD_LAZY | RTLD_NOW)) == 0) mode |= RTLD_LAZY;
    const char *path = NULL;
    if (!rt_val_is_none(a[0])) {
        path = ct_extract_cstr_name(a[0], "library name");
    }
    const char *err = NULL;
    void *h = ct_dlopen_with_fallback(path, mode, &err);
    if (!h) {
        rt_fail("OSError", err ? err : "dlopen failed");
    }
    return ct_u64_val((uint64_t)(uintptr_t)h);
}

static rt_val ct_fn_dlsym(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "dlsym() takes exactly 2 arguments (%lld given)", (long long)n);
    void *h = (void *)(uintptr_t)ct_to_u64_wrap(a[0]);
    const char *name = ct_extract_cstr_name(a[1], "symbol name");
    void *sym = dlsym(h, name);
    if (!sym) {
        const char *err = dlerror();
        rt_fail("OSError", err ? err : "symbol not found");
    }
    return ct_u64_val((uint64_t)(uintptr_t)sym);
}

static rt_val ct_fn_dlclose(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "dlclose() takes exactly 1 argument (%lld given)", (long long)n);
    void *h = (void *)(uintptr_t)ct_to_u64_wrap(a[0]);
    if (dlclose(h) != 0) {
        const char *err = dlerror();
        rt_fail("OSError", err ? err : "dlclose failed");
    }
    return rt_val_none();
}

static rt_val ct_fn_call_function(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "call_function() takes exactly 2 arguments (%lld given)", (long long)n);
    uintptr_t addr = (uintptr_t)ct_to_u64_wrap(a[0]);
    if (!addr) rt_fail("ValueError", "NULL function pointer");
    if (!rt_val_is_tuple(a[1])) rt_fail("TypeError", "arguments must be a tuple");
    rt_tuple *tup = rt_val_tuple_ptr(a[1]);
    int64_t nargs = tup->len;
    ffi_type *arg_ffis_stack[16];
    void *arg_ptrs_stack[16];
    ct_arg_slot slots_stack[16];
    ffi_type **arg_ffis = (nargs <= 16) ? arg_ffis_stack : (ffi_type **)rt_alloc((size_t)nargs * sizeof(ffi_type *));
    void **arg_ptrs = (nargs <= 16) ? arg_ptrs_stack : (void **)rt_alloc((size_t)nargs * sizeof(void *));
    ct_arg_slot *slots = (nargs <= 16) ? slots_stack : (ct_arg_slot *)rt_alloc((size_t)nargs * sizeof(ct_arg_slot));
    for (int64_t i = 0; i < nargs; i++) {
        ct_ffi_prepare_arg(tup->items[i], rt_val_dummy(), 0, &arg_ffis[i], &arg_ptrs[i], &slots[i]);
    }
    ffi_cif cif;
    if (ffi_prep_cif(&cif, FFI_DEFAULT_ABI, (unsigned)nargs, &ffi_type_sint, arg_ffis) != FFI_OK) {
        rt_fail("RuntimeError", "ffi_prep_cif failed");
    }
    ffi_sarg r = 0;
    void (*fn_ptr)(void) = NULL;
    void *raw_addr = (void *)addr;
    memcpy(&fn_ptr, &raw_addr, sizeof fn_ptr);
    rt_gc_detach_guard dg;
    rt_gc_detach_enter(&dg);
    ffi_call(&cif, fn_ptr, &r, arg_ptrs);
    rt_gc_detach_leave(&dg);
    return rt_val_int((int64_t)(int)r);
}

static rt_val ct_fn_pyobj_from_ptr(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "PyObj_FromPtr() takes exactly one argument (%lld given)", (long long)n);
    (void)ct_to_u64_wrap(a[0]);
    rt_fail("NotImplementedError", "PyObj_FromPtr is not supported without CPython refcounted objects");
}

static rt_val ct_fn_py_incref_decref(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "takes exactly one argument (%lld given)", (long long)n);
    (void)a;
    return rt_val_none();
}

static rt_val ct_fn_format_error(rt_val *a, int64_t n)
{
    int code = (n >= 1) ? (int)ct_to_i64(a[0]) : ct_errno_val;
    return sys_cstr(strerror(code));
}

static rt_val ct_fn_unpickle(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_val_is_class(a[0])) rt_fail("TypeError", "_unpickle() takes 2 arguments");
    rt_val new_fn = rt_val_getattr(a[0], rt_name_c("__new__"));
    rt_val obj = rt_val_call(new_fn, &a[0], 1);
    if (rt_val_is_tuple(a[1]) && rt_val_tuple_ptr(a[1])->len == 2) {
        rt_val ss_fn = rt_val_getattr(obj, rt_name_c("__setstate__"));
        rt_val_call(ss_fn, rt_val_tuple_ptr(a[1])->items, 2);
    }
    return obj;
}

static rt_val ct_fn_dyld_cache(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    return rt_val_bool(0);
}

static rt_val ct_fn_mod_getattr(rt_val *a, int64_t n)
{
    if (n != 1 || !rt_val_is_str(a[0])) rt_fail("TypeError", "__getattr__ expects attribute name");
    if (rt_val_str_ptr(a[0])->len == 11 && memcmp(rt_val_str_ptr(a[0])->p, "__version__", 11) == 0) {
        return sys_cstr("1.1.0");
    }
    rt_fail_fmt("AttributeError", "module '_ctypes' has no attribute '%s'", rt_val_str_ptr(a[0])->p);
}

/* ---------- Class tables & initialization ---------- */

static const char *const ct_var_self_pnames[] = { "self" };
static const rt_sig ct_var_self_sig = { .nposonly = 1, .nkwonly = 0, .varargs = 1, .varkw = 1 };

SYS_FUNC(ctf_meta_mul, ct_meta_mul, "PyCType.__mul__");
SYS_FUNC(ctf_meta_rmul, ct_meta_rmul, "PyCType.__rmul__");
SYS_FUNC(ctf_meta_from_buffer, ct_meta_from_buffer, "from_buffer");
SYS_FUNC(ctf_meta_from_buffer_copy, ct_meta_from_buffer_copy, "from_buffer_copy");
SYS_FUNC(ctf_meta_from_address, ct_meta_from_address, "from_address");
SYS_FUNC(ctf_meta_from_param, ct_meta_from_param, "from_param");
SYS_FUNC(ctf_meta_in_dll, ct_meta_in_dll, "in_dll");

SYS_FUNC(ctf_simple_meta_new, ct_simple_meta_new, "PyCSimpleType.__new__");
SYS_FUNC(ctf_struct_meta_new, ct_struct_meta_new, "PyCStructType.__new__");
SYS_FUNC(ctf_struct_meta_setattr, ct_struct_meta_setattr, "PyCStructType.__setattr__");
SYS_FUNC(ctf_union_meta_new, ct_union_meta_new, "UnionType.__new__");
SYS_FUNC(ctf_union_meta_setattr, ct_union_meta_setattr, "UnionType.__setattr__");
SYS_FUNC(ctf_array_meta_new, ct_array_meta_new, "PyCArrayType.__new__");
SYS_FUNC(ctf_ptr_meta_new, ct_ptr_meta_new, "PyCPointerType.__new__");
SYS_FUNC(ctf_ptr_meta_set_type, ct_ptr_meta_set_type, "PyCPointerType.set_type");
SYS_FUNC(ctf_funcptr_meta_new, ct_funcptr_meta_new, "PyCFuncPtrType.__new__");

static rt_slot ct_meta_simple_slots[] = {
    IOS("__new__", ctf_simple_meta_new),
    IOS("__mul__", ctf_meta_mul),
    IOS("__rmul__", ctf_meta_rmul),
    IOS("from_buffer", ctf_meta_from_buffer),
    IOS("from_buffer_copy", ctf_meta_from_buffer_copy),
    IOS("from_address", ctf_meta_from_address),
    IOS("from_param", ctf_meta_from_param),
    IOS("in_dll", ctf_meta_in_dll),
};

static rt_slot ct_meta_struct_slots[] = {
    IOS("__new__", ctf_struct_meta_new),
    IOS("__setattr__", ctf_struct_meta_setattr),
    IOS("__mul__", ctf_meta_mul),
    IOS("__rmul__", ctf_meta_rmul),
    IOS("from_buffer", ctf_meta_from_buffer),
    IOS("from_buffer_copy", ctf_meta_from_buffer_copy),
    IOS("from_address", ctf_meta_from_address),
    IOS("from_param", ctf_meta_from_param),
    IOS("in_dll", ctf_meta_in_dll),
};

static rt_slot ct_meta_union_slots[] = {
    IOS("__new__", ctf_union_meta_new),
    IOS("__setattr__", ctf_union_meta_setattr),
    IOS("__mul__", ctf_meta_mul),
    IOS("__rmul__", ctf_meta_rmul),
    IOS("from_buffer", ctf_meta_from_buffer),
    IOS("from_buffer_copy", ctf_meta_from_buffer_copy),
    IOS("from_address", ctf_meta_from_address),
    IOS("from_param", ctf_meta_from_param),
    IOS("in_dll", ctf_meta_in_dll),
};

static rt_slot ct_meta_array_slots[] = {
    IOS("__new__", ctf_array_meta_new),
    IOS("__mul__", ctf_meta_mul),
    IOS("__rmul__", ctf_meta_rmul),
    IOS("from_buffer", ctf_meta_from_buffer),
    IOS("from_buffer_copy", ctf_meta_from_buffer_copy),
    IOS("from_address", ctf_meta_from_address),
    IOS("from_param", ctf_meta_from_param),
    IOS("in_dll", ctf_meta_in_dll),
};

static rt_slot ct_meta_pointer_slots[] = {
    IOS("__new__", ctf_ptr_meta_new),
    IOS("__mul__", ctf_meta_mul),
    IOS("__rmul__", ctf_meta_rmul),
    IOS("from_buffer", ctf_meta_from_buffer),
    IOS("from_buffer_copy", ctf_meta_from_buffer_copy),
    IOS("from_address", ctf_meta_from_address),
    IOS("from_param", ctf_meta_from_param),
    IOS("in_dll", ctf_meta_in_dll),
    IOS("set_type", ctf_ptr_meta_set_type),
};

static rt_slot ct_meta_funcptr_slots[] = {
    IOS("__new__", ctf_funcptr_meta_new),
    IOS("__mul__", ctf_meta_mul),
    IOS("__rmul__", ctf_meta_rmul),
    IOS("from_buffer", ctf_meta_from_buffer),
    IOS("from_buffer_copy", ctf_meta_from_buffer_copy),
    IOS("from_address", ctf_meta_from_address),
    IOS("from_param", ctf_meta_from_param),
    IOS("in_dll", ctf_meta_in_dll),
};

static rt_class *ct_type_bases[1] = { &rt_type_type };

static rt_class ct_meta_simple = {
    .name = "PyCSimpleType",
    .slots = ct_meta_simple_slots,
    .nslots = (int32_t)(sizeof ct_meta_simple_slots / sizeof ct_meta_simple_slots[0]),
    .bases = ct_type_bases,
    .nbases = 1,
};
static rt_class ct_meta_struct = {
    .name = "PyCStructType",
    .slots = ct_meta_struct_slots,
    .nslots = (int32_t)(sizeof ct_meta_struct_slots / sizeof ct_meta_struct_slots[0]),
    .bases = ct_type_bases,
    .nbases = 1,
};
static rt_class ct_meta_union = {
    .name = "UnionType",
    .slots = ct_meta_union_slots,
    .nslots = (int32_t)(sizeof ct_meta_union_slots / sizeof ct_meta_union_slots[0]),
    .bases = ct_type_bases,
    .nbases = 1,
};
static rt_class ct_meta_array = {
    .name = "PyCArrayType",
    .slots = ct_meta_array_slots,
    .nslots = (int32_t)(sizeof ct_meta_array_slots / sizeof ct_meta_array_slots[0]),
    .bases = ct_type_bases,
    .nbases = 1,
};
static rt_class ct_meta_pointer = {
    .name = "PyCPointerType",
    .slots = ct_meta_pointer_slots,
    .nslots = (int32_t)(sizeof ct_meta_pointer_slots / sizeof ct_meta_pointer_slots[0]),
    .bases = ct_type_bases,
    .nbases = 1,
};
static rt_class ct_meta_funcptr = {
    .name = "PyCFuncPtrType",
    .slots = ct_meta_funcptr_slots,
    .nslots = (int32_t)(sizeof ct_meta_funcptr_slots / sizeof ct_meta_funcptr_slots[0]),
    .bases = ct_type_bases,
    .nbases = 1,
};

/* _CData slots */
SYS_FUNC(ctf_cdata_b_base, ct_cdata_b_base, "_CData._b_base_");
SYS_FUNC(ctf_cdata_b_needsfree, ct_cdata_b_needsfree, "_CData._b_needsfree_");
SYS_FUNC(ctf_cdata_objects, ct_cdata_objects, "_CData._objects");
SYS_FUNC(ctf_cdata_bytes, ct_cdata_bytes, "_CData.__bytes__");
SYS_FUNC(ctf_cdata_from_outparam, ct_cdata_from_outparam, "_CData.__ctypes_from_outparam__");
SYS_FUNC(ctf_cdata_setstate, ct_cdata_setstate, "_CData.__setstate__");

static rt_slot ct_cdata_slots[] = {
    IOS("__bytes__", ctf_cdata_bytes),
    IOS("__ctypes_from_outparam__", ctf_cdata_from_outparam),
    IOS("__setstate__", ctf_cdata_setstate),
};
static rt_class ct_cdata_class = {
    .name = "_CData",
    .slots = ct_cdata_slots,
    .nslots = (int32_t)(sizeof ct_cdata_slots / sizeof ct_cdata_slots[0]),
    .size = sizeof(rt_cdata),
};
static rt_class *ct_cdata_bases[1] = { &ct_cdata_class };

/* _SimpleCData slots */
SYS_FUNC(ctf_simple_new, ct_simple_new, "_SimpleCData.__new__");
SYS_FUNC(ctf_simple_init, ct_simple_init, "_SimpleCData.__init__");
SYS_FUNC(ctf_simple_get_val, ct_simple_get_value, "_SimpleCData.value");
SYS_FUNC(ctf_simple_set_val, ct_simple_set_value, "_SimpleCData.value");
SYS_FUNC(ctf_simple_repr, ct_simple_repr, "_SimpleCData.__repr__");
SYS_FUNC(ctf_simple_bool, ct_simple_bool, "_SimpleCData.__bool__");
SYS_FUNC(ctf_simple_outparam, ct_simple_from_outparam, "_SimpleCData.__ctypes_from_outparam__");

static rt_slot ct_simple_slots[] = {
    IOS("__new__", ctf_simple_new),
    IOS("__init__", ctf_simple_init),
    IOS("__repr__", ctf_simple_repr),
    IOS("__bool__", ctf_simple_bool),
    IOS("__ctypes_from_outparam__", ctf_simple_outparam),
};
static rt_class ct_simple_class = {
    .name = "_SimpleCData",
    .slots = ct_simple_slots,
    .nslots = (int32_t)(sizeof ct_simple_slots / sizeof ct_simple_slots[0]),
    .size = sizeof(rt_cdata),
    .bases = ct_cdata_bases,
    .nbases = 1,
    .meta = &ct_meta_simple,
};

/* Structure & Union slots */
static rt_func ctf_struct_new = {
    .fn = ct_struct_new, .name = "Structure.__new__", .nparams = 1, .ndefaults = 0, .defaults = NULL,
    .pnames = ct_var_self_pnames, .sig = &ct_var_self_sig
};
static rt_func ctf_struct_init = {
    .fn = ct_struct_init, .name = "Structure.__init__", .nparams = 1, .ndefaults = 0, .defaults = NULL,
    .pnames = ct_var_self_pnames, .sig = &ct_var_self_sig
};
static rt_slot ct_struct_slots[] = {
    IOS("__new__", ctf_struct_new),
    IOS("__init__", ctf_struct_init),
};
static rt_class ct_struct_class = {
    .name = "Structure",
    .slots = ct_struct_slots,
    .nslots = (int32_t)(sizeof ct_struct_slots / sizeof ct_struct_slots[0]),
    .size = sizeof(rt_cdata),
    .bases = ct_cdata_bases,
    .nbases = 1,
    .meta = &ct_meta_struct,
};
static rt_class ct_union_class = {
    .name = "Union",
    .slots = ct_struct_slots,
    .nslots = (int32_t)(sizeof ct_struct_slots / sizeof ct_struct_slots[0]),
    .size = sizeof(rt_cdata),
    .bases = ct_cdata_bases,
    .nbases = 1,
    .meta = &ct_meta_union,
};

/* Array slots */
SYS_FUNC(ctf_array_new, ct_array_new, "Array.__new__");
SYS_FUNC(ctf_array_init, ct_array_init, "Array.__init__");
SYS_FUNC(ctf_array_len, ct_array_len, "Array.__len__");
SYS_FUNC(ctf_array_getitem, ct_array_getitem, "Array.__getitem__");
SYS_FUNC(ctf_array_setitem, ct_array_setitem, "Array.__setitem__");
SYS_FUNC(ctf_array_iter, ct_array_iter, "Array.__iter__");

static rt_slot ct_array_slots[] = {
    IOS("__new__", ctf_array_new),
    IOS("__init__", ctf_array_init),
    IOS("__len__", ctf_array_len),
    IOS("__getitem__", ctf_array_getitem),
    IOS("__setitem__", ctf_array_setitem),
    IOS("__iter__", ctf_array_iter),
};
static rt_class ct_array_class = {
    .name = "Array",
    .slots = ct_array_slots,
    .nslots = (int32_t)(sizeof ct_array_slots / sizeof ct_array_slots[0]),
    .size = sizeof(rt_cdata),
    .bases = ct_cdata_bases,
    .nbases = 1,
    .meta = &ct_meta_array,
};

SYS_FUNC(ctf_arr_iter_self, ct_arr_iter_self, "array_iterator.__iter__");
SYS_FUNC(ctf_arr_iter_next, ct_arr_iter_next, "array_iterator.__next__");
static rt_slot ct_arr_iter_slots[] = {
    IOS("__iter__", ctf_arr_iter_self),
    IOS("__next__", ctf_arr_iter_next),
};
static rt_class ct_arr_iter_class = {
    .name = "array_iterator",
    .slots = ct_arr_iter_slots,
    .nslots = 2,
    .size = sizeof(rt_ct_arr_iter),
};

/* _Pointer slots */
SYS_FUNC(ctf_ptr_new, ct_ptr_new, "_Pointer.__new__");
SYS_FUNC(ctf_ptr_init, ct_ptr_init, "_Pointer.__init__");
SYS_FUNC(ctf_ptr_get_contents, ct_ptr_get_contents, "_Pointer.contents");
SYS_FUNC(ctf_ptr_set_contents, ct_ptr_set_contents, "_Pointer.contents");
SYS_FUNC(ctf_ptr_getitem, ct_ptr_getitem, "_Pointer.__getitem__");
SYS_FUNC(ctf_ptr_setitem, ct_ptr_setitem, "_Pointer.__setitem__");
SYS_FUNC(ctf_ptr_bool, ct_ptr_bool, "_Pointer.__bool__");

static rt_slot ct_pointer_slots[] = {
    IOS("__new__", ctf_ptr_new),
    IOS("__init__", ctf_ptr_init),
    IOS("__getitem__", ctf_ptr_getitem),
    IOS("__setitem__", ctf_ptr_setitem),
    IOS("__bool__", ctf_ptr_bool),
};
static rt_class ct_pointer_class = {
    .name = "_Pointer",
    .slots = ct_pointer_slots,
    .nslots = (int32_t)(sizeof ct_pointer_slots / sizeof ct_pointer_slots[0]),
    .size = sizeof(rt_cdata),
    .bases = ct_cdata_bases,
    .nbases = 1,
    .meta = &ct_meta_pointer,
};

/* CFuncPtr slots */
SYS_FUNC(ctf_funcptr_new, ct_funcptr_new, "CFuncPtr.__new__");
SYS_FUNC(ctf_funcptr_init, ct_funcptr_init, "CFuncPtr.__init__");
static rt_func ctf_funcptr_call = {
    .fn = ct_funcptr_call, .name = "CFuncPtr.__call__", .nparams = 1, .ndefaults = 0, .defaults = NULL,
    .pnames = ct_var_self_pnames, .sig = &ct_var_self_sig
};
SYS_FUNC(ctf_funcptr_bool, ct_funcptr_bool, "CFuncPtr.__bool__");
SYS_FUNC(ctf_funcptr_get_restype, ct_funcptr_get_restype, "CFuncPtr.restype");
SYS_FUNC(ctf_funcptr_set_restype, ct_funcptr_set_restype, "CFuncPtr.restype");
SYS_FUNC(ctf_funcptr_get_argtypes, ct_funcptr_get_argtypes, "CFuncPtr.argtypes");
SYS_FUNC(ctf_funcptr_set_argtypes, ct_funcptr_set_argtypes, "CFuncPtr.argtypes");
SYS_FUNC(ctf_funcptr_get_errcheck, ct_funcptr_get_errcheck, "CFuncPtr.errcheck");
SYS_FUNC(ctf_funcptr_set_errcheck, ct_funcptr_set_errcheck, "CFuncPtr.errcheck");

static rt_slot ct_funcptr_slots[] = {
    IOS("__new__", ctf_funcptr_new),
    IOS("__init__", ctf_funcptr_init),
    IOS("__call__", ctf_funcptr_call),
    IOS("__bool__", ctf_funcptr_bool),
};
static rt_class ct_funcptr_class = {
    .name = "CFuncPtr",
    .slots = ct_funcptr_slots,
    .nslots = (int32_t)(sizeof ct_funcptr_slots / sizeof ct_funcptr_slots[0]),
    .size = sizeof(rt_cdata),
    .bases = ct_cdata_bases,
    .nbases = 1,
    .meta = &ct_meta_funcptr,
};

/* CField slots */
SYS_FUNC(ctf_cfield_get, ct_cfield_get, "CField.__get__");
SYS_FUNC(ctf_cfield_set, ct_cfield_set, "CField.__set__");
SYS_FUNC(ctf_cfield_repr, ct_cfield_repr, "CField.__repr__");
SYS_FUNC(ctf_cfield_offset, ct_cfield_prop_offset, "CField.offset");
SYS_FUNC(ctf_cfield_size, ct_cfield_prop_size, "CField.size");
SYS_FUNC(ctf_cfield_byte_offset, ct_cfield_prop_byte_offset, "CField.byte_offset");
SYS_FUNC(ctf_cfield_byte_size, ct_cfield_prop_byte_size, "CField.byte_size");
SYS_FUNC(ctf_cfield_bit_offset, ct_cfield_prop_bit_offset, "CField.bit_offset");
SYS_FUNC(ctf_cfield_bit_size, ct_cfield_prop_bit_size, "CField.bit_size");
SYS_FUNC(ctf_cfield_is_bitfield, ct_cfield_prop_is_bitfield, "CField.is_bitfield");
SYS_FUNC(ctf_cfield_is_anonymous, ct_cfield_prop_is_anonymous, "CField.is_anonymous");
SYS_FUNC(ctf_cfield_name, ct_cfield_prop_name, "CField.name");
SYS_FUNC(ctf_cfield_type, ct_cfield_prop_type, "CField.type");

static rt_slot ct_cfield_slots[] = {
    IOS("__get__", ctf_cfield_get),
    IOS("__set__", ctf_cfield_set),
    IOS("__repr__", ctf_cfield_repr),
};
static rt_class ct_cfield_class = {
    .name = "CField",
    .slots = ct_cfield_slots,
    .nslots = 3,
    .size = sizeof(rt_cfield),
};

/* CArgObject slots */
SYS_FUNC(ctf_carg_obj, ct_carg_obj, "CArgObject._obj");
SYS_FUNC(ctf_carg_repr, ct_carg_repr, "CArgObject.__repr__");
static rt_slot ct_carg_slots[] = {
    IOS("__repr__", ctf_carg_repr),
};
static rt_class ct_carg_class = {
    .name = "CArgObject",
    .slots = ct_carg_slots,
    .nslots = 1,
    .size = sizeof(rt_carg),
};

/* ArgumentError */
static rt_class *ct_exc_bases[1] = { &rt_exc_Exception };
static rt_class ct_arg_error_class = {
    .name = "ArgumentError",
    .size = sizeof(struct rt_exc),
    .bases = ct_exc_bases,
    .nbases = 1,
};

/* Module functions */
static rt_func ctf_mod_sizeof = { .fn = ct_fn_sizeof, .name = "sizeof", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_alignment = { .fn = ct_fn_alignment, .name = "alignment", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_addressof = { .fn = ct_fn_addressof, .name = "addressof", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_byref = { .fn = ct_fn_byref, .name = "byref", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_resize = { .fn = ct_fn_resize, .name = "resize", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_get_errno = { .fn = ct_fn_get_errno, .name = "get_errno", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_set_errno = { .fn = ct_fn_set_errno, .name = "set_errno", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_buffer_info = { .fn = ct_fn_buffer_info, .name = "buffer_info", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_dlopen = { .fn = ct_fn_dlopen, .name = "dlopen", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_dlsym = { .fn = ct_fn_dlsym, .name = "dlsym", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_dlclose = { .fn = ct_fn_dlclose, .name = "dlclose", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_call_function = { .fn = ct_fn_call_function, .name = "call_function", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_call_cdecl = { .fn = ct_fn_call_function, .name = "call_cdeclfunction", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_pyobj = { .fn = ct_fn_pyobj_from_ptr, .name = "PyObj_FromPtr", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_incref = { .fn = ct_fn_py_incref_decref, .name = "Py_INCREF", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_decref = { .fn = ct_fn_py_incref_decref, .name = "Py_DECREF", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_format_error = { .fn = ct_fn_format_error, .name = "FormatError", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_unpickle = { .fn = ct_fn_unpickle, .name = "_unpickle", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_dyld = { .fn = ct_fn_dyld_cache, .name = "_dyld_shared_cache_contains_path", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func ctf_mod_getattr = { .fn = ct_fn_mod_getattr, .name = "__getattr__", .nparams = -1, .has_env = RT_FUNC_NOBIND };

static void ct_init_classes(void)
{
    if (ct_classes_ready) return;
    ct_classes_ready = 1;
    ct_ensure_roots();
    rt_cls_enable();
    rt_ctypes_get_buf = ct_buf_hook_impl;

    rt_class_init(&ct_meta_simple);
    rt_class_init(&ct_meta_struct);
    rt_class_init(&ct_meta_union);
    rt_class_init(&ct_meta_array);
    rt_class_init(&ct_meta_pointer);
    rt_class_init(&ct_meta_funcptr);

    rt_class_init(&ct_cdata_class);
    rt_class_init(&ct_simple_class);
    rt_class_init(&ct_struct_class);
    rt_class_init(&ct_union_class);
    rt_class_init(&ct_array_class);
    rt_class_init(&ct_arr_iter_class);
    rt_class_init(&ct_pointer_class);
    rt_class_init(&ct_funcptr_class);
    rt_class_init(&ct_cfield_class);
    rt_class_init(&ct_carg_class);
    rt_class_init(&ct_arg_error_class);

    ct_set_rw_prop(&ct_cdata_class, "_b_base_", &ctf_cdata_b_base, NULL);
    ct_set_rw_prop(&ct_cdata_class, "_b_needsfree_", &ctf_cdata_b_needsfree, NULL);
    ct_set_rw_prop(&ct_cdata_class, "_objects", &ctf_cdata_objects, NULL);

    ct_set_rw_prop(&ct_simple_class, "value", &ctf_simple_get_val, &ctf_simple_set_val);
    ct_set_rw_prop(&ct_pointer_class, "contents", &ctf_ptr_get_contents, &ctf_ptr_set_contents);
    ct_set_rw_prop(&ct_funcptr_class, "restype", &ctf_funcptr_get_restype, &ctf_funcptr_set_restype);
    ct_set_rw_prop(&ct_funcptr_class, "argtypes", &ctf_funcptr_get_argtypes, &ctf_funcptr_set_argtypes);
    ct_set_rw_prop(&ct_funcptr_class, "errcheck", &ctf_funcptr_get_errcheck, &ctf_funcptr_set_errcheck);

    ct_set_rw_prop(&ct_cfield_class, "offset", &ctf_cfield_offset, NULL);
    ct_set_rw_prop(&ct_cfield_class, "size", &ctf_cfield_size, NULL);
    ct_set_rw_prop(&ct_cfield_class, "byte_offset", &ctf_cfield_byte_offset, NULL);
    ct_set_rw_prop(&ct_cfield_class, "byte_size", &ctf_cfield_byte_size, NULL);
    ct_set_rw_prop(&ct_cfield_class, "bit_offset", &ctf_cfield_bit_offset, NULL);
    ct_set_rw_prop(&ct_cfield_class, "bit_size", &ctf_cfield_bit_size, NULL);
    ct_set_rw_prop(&ct_cfield_class, "is_bitfield", &ctf_cfield_is_bitfield, NULL);
    ct_set_rw_prop(&ct_cfield_class, "is_anonymous", &ctf_cfield_is_anonymous, NULL);
    ct_set_rw_prop(&ct_cfield_class, "name", &ctf_cfield_name, NULL);
    ct_set_rw_prop(&ct_cfield_class, "type", &ctf_cfield_type, NULL);

    ct_set_rw_prop(&ct_carg_class, "_obj", &ctf_carg_obj, NULL);

    ntab_put((ntab **)&ct_cdata_class.extra, rt_name_c("__module__"), sys_cstr("_ctypes"));
    ntab_put((ntab **)&ct_simple_class.extra, rt_name_c("__module__"), sys_cstr("_ctypes"));
    ntab_put((ntab **)&ct_struct_class.extra, rt_name_c("__module__"), sys_cstr("_ctypes"));
    ntab_put((ntab **)&ct_union_class.extra, rt_name_c("__module__"), sys_cstr("_ctypes"));
    ntab_put((ntab **)&ct_array_class.extra, rt_name_c("__module__"), sys_cstr("_ctypes"));
    ntab_put((ntab **)&ct_pointer_class.extra, rt_name_c("__module__"), sys_cstr("_ctypes"));
    ntab_put((ntab **)&ct_funcptr_class.extra, rt_name_c("__module__"), sys_cstr("_ctypes"));
    ntab_put((ntab **)&ct_cfield_class.extra, rt_name_c("__module__"), sys_cstr("ctypes"));
    ntab_put((ntab **)&ct_arg_error_class.extra, rt_name_c("__module__"), sys_cstr("ctypes"));
}

static void nm_build__ctypes(rt_obj *m)
{
    static const char doc[] = "Create and manipulate C compatible data types in Python.";
    ct_init_classes();
    nm_set(m, "__doc__", rt_val_str((rt_str){ doc, (int64_t)(sizeof doc - 1) }));
    nm_set(m, "_CData", rt_val_class(&ct_cdata_class));
    nm_set(m, "_SimpleCData", rt_val_class(&ct_simple_class));
    nm_set(m, "Structure", rt_val_class(&ct_struct_class));
    nm_set(m, "Union", rt_val_class(&ct_union_class));
    nm_set(m, "Array", rt_val_class(&ct_array_class));
    nm_set(m, "_Pointer", rt_val_class(&ct_pointer_class));
    nm_set(m, "CFuncPtr", rt_val_class(&ct_funcptr_class));
    nm_set(m, "CField", rt_val_class(&ct_cfield_class));
    nm_set(m, "ArgumentError", rt_val_class(&ct_arg_error_class));
    nm_set(m, "FormatError", sys_func_val(&ctf_mod_format_error));

    nm_set(m, "sizeof", sys_func_val(&ctf_mod_sizeof));
    nm_set(m, "alignment", sys_func_val(&ctf_mod_alignment));
    nm_set(m, "addressof", sys_func_val(&ctf_mod_addressof));
    nm_set(m, "byref", sys_func_val(&ctf_mod_byref));
    nm_set(m, "resize", sys_func_val(&ctf_mod_resize));
    nm_set(m, "get_errno", sys_func_val(&ctf_mod_get_errno));
    nm_set(m, "set_errno", sys_func_val(&ctf_mod_set_errno));
    nm_set(m, "buffer_info", sys_func_val(&ctf_mod_buffer_info));

    nm_set(m, "PyObj_FromPtr", sys_func_val(&ctf_mod_pyobj));
    nm_set(m, "Py_INCREF", sys_func_val(&ctf_mod_incref));
    nm_set(m, "Py_DECREF", sys_func_val(&ctf_mod_decref));

    nm_set(m, "dlopen", sys_func_val(&ctf_mod_dlopen));
    nm_set(m, "dlsym", sys_func_val(&ctf_mod_dlsym));
    nm_set(m, "dlclose", sys_func_val(&ctf_mod_dlclose));
    nm_set(m, "call_function", sys_func_val(&ctf_mod_call_function));
    nm_set(m, "call_cdeclfunction", sys_func_val(&ctf_mod_call_cdecl));

    nm_set(m, "RTLD_LOCAL", rt_val_int(CT_RTLD_LOCAL));
    nm_set(m, "RTLD_GLOBAL", rt_val_int(CT_RTLD_GLOBAL));
    nm_set(m, "SIZEOF_TIME_T", rt_val_int((int64_t)sizeof(time_t)));
    nm_set(m, "CTYPES_MAX_ARGCOUNT", rt_val_int(CT_MAX_ARGCOUNT));
    nm_set(m, "FUNCFLAG_CDECL", rt_val_int(CT_FUNCFLAG_CDECL));
    nm_set(m, "FUNCFLAG_PYTHONAPI", rt_val_int(CT_FUNCFLAG_PYTHONAPI));
    nm_set(m, "FUNCFLAG_USE_ERRNO", rt_val_int(CT_FUNCFLAG_USE_ERRNO));
    nm_set(m, "FUNCFLAG_USE_LASTERROR", rt_val_int(CT_FUNCFLAG_USE_LASTERROR));

    nm_set(m, "_memmove_addr", ct_u64_val((uint64_t)(uintptr_t)&ct_sentinel_memmove));
    nm_set(m, "_memset_addr", ct_u64_val((uint64_t)(uintptr_t)&ct_sentinel_memset));
    nm_set(m, "_string_at_addr", ct_u64_val((uint64_t)(uintptr_t)&ct_sentinel_string_at));
    nm_set(m, "_wstring_at_addr", ct_u64_val((uint64_t)(uintptr_t)&ct_sentinel_wstring_at));
    nm_set(m, "_cast_addr", ct_u64_val((uint64_t)(uintptr_t)&ct_sentinel_cast));
    nm_set(m, "_memoryview_at_addr", ct_u64_val((uint64_t)(uintptr_t)&ct_sentinel_memoryview_at));
    nm_set(m, "_unpickle", sys_func_val(&ctf_mod_unpickle));
    nm_set(m, "_dyld_shared_cache_contains_path", sys_func_val(&ctf_mod_dyld));
    nm_set(m, "__getattr__", sys_func_val(&ctf_mod_getattr));
}

void rt_reg_mod__ctypes(void)
{
    rt_native_register("_ctypes", nm_build__ctypes);
}
