/* canopy runtime: native core `_cffi_backend` (zero libpython, backed by on-demand libffi + dlopen).
 * Supports CFFI ABI mode (`ffi = cffi.FFI(); ffi.cdef(...); ffi.dlopen(...)`) through the module-level
 * `_cffi_backend` functions and precompiled CFFI 1.0 API-mode `.so` wheels (e.g. `raylib._raylib_cffi`,
 * via `rt_cffi_load_ext` + the CPython C-API shim in rt_core_cffi_shim.c).
 * Plain ISO C11 only: zero compiler extensions, warning-free under -std=c11 -pedantic-errors -Wall -Wextra -Werror. */

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#if defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

/* ---------- CFFI 1.0 binary ABI (cffi/parse_c_type.h, _cffi_include.h) ---------- */

typedef void *cffi_opcode_t;
#define CFFI_GETOP(op)  ((unsigned char)(uintptr_t)(op))
#define CFFI_GETARG(op) (((intptr_t)(op)) >> 8)

#define CFFI_OP_PRIMITIVE       1
#define CFFI_OP_POINTER         3
#define CFFI_OP_ARRAY           5
#define CFFI_OP_OPEN_ARRAY      7
#define CFFI_OP_STRUCT_UNION    9
#define CFFI_OP_ENUM           11
#define CFFI_OP_FUNCTION       13
#define CFFI_OP_FUNCTION_END   15
#define CFFI_OP_NOOP           17
#define CFFI_OP_BITFIELD       19
#define CFFI_OP_TYPENAME       21
#define CFFI_OP_CPYTHON_BLTN_V 23
#define CFFI_OP_CPYTHON_BLTN_N 25
#define CFFI_OP_CPYTHON_BLTN_O 27
#define CFFI_OP_CONSTANT       29
#define CFFI_OP_CONSTANT_INT   31
#define CFFI_OP_GLOBAL_VAR     33
#define CFFI_OP_DLOPEN_FUNC    35
#define CFFI_OP_DLOPEN_CONST   37
#define CFFI_OP_GLOBAL_VAR_F   39
#define CFFI_OP_EXTERN_PYTHON  41

#define CFFI_PRIM_VOID          0
#define CFFI_PRIM_BOOL          1
#define CFFI_PRIM_CHAR          2
#define CFFI_PRIM_SCHAR         3
#define CFFI_PRIM_UCHAR         4
#define CFFI_PRIM_SHORT         5
#define CFFI_PRIM_USHORT        6
#define CFFI_PRIM_INT           7
#define CFFI_PRIM_UINT          8
#define CFFI_PRIM_LONG          9
#define CFFI_PRIM_ULONG        10
#define CFFI_PRIM_LONGLONG     11
#define CFFI_PRIM_ULONGLONG    12
#define CFFI_PRIM_FLOAT        13
#define CFFI_PRIM_DOUBLE       14
#define CFFI_PRIM_LONGDOUBLE   15
#define CFFI_PRIM_WCHAR        16
#define CFFI_PRIM_INT8         17
#define CFFI_PRIM_UINT8        18
#define CFFI_PRIM_INT16        19
#define CFFI_PRIM_UINT16       20
#define CFFI_PRIM_INT32        21
#define CFFI_PRIM_UINT32       22
#define CFFI_PRIM_INT64        23
#define CFFI_PRIM_UINT64       24
#define CFFI_PRIM_INTPTR       25
#define CFFI_PRIM_UINTPTR      26
#define CFFI_PRIM_PTRDIFF      27
#define CFFI_PRIM_SIZE         28
#define CFFI_PRIM_SSIZE        29
#define CFFI_PRIM_INT_LEAST8   30
#define CFFI_PRIM_UINT_LEAST8  31
#define CFFI_PRIM_INT_LEAST16  32
#define CFFI_PRIM_UINT_LEAST16 33
#define CFFI_PRIM_INT_LEAST32  34
#define CFFI_PRIM_UINT_LEAST32 35
#define CFFI_PRIM_INT_LEAST64  36
#define CFFI_PRIM_UINT_LEAST64 37
#define CFFI_PRIM_INT_FAST8    38
#define CFFI_PRIM_UINT_FAST8   39
#define CFFI_PRIM_INT_FAST16   40
#define CFFI_PRIM_UINT_FAST16  41
#define CFFI_PRIM_INT_FAST32   42
#define CFFI_PRIM_UINT_FAST32  43
#define CFFI_PRIM_INT_FAST64   44
#define CFFI_PRIM_UINT_FAST64  45
#define CFFI_PRIM_INTMAX       46
#define CFFI_PRIM_UINTMAX      47
#define CFFI_PRIM_FLOATCOMPLEX 48
#define CFFI_PRIM_DOUBLECOMPLEX 49
#define CFFI_PRIM_CHAR16       50
#define CFFI_PRIM_CHAR32       51
#define CFFI_PRIM_COUNT        64

#define CFFI_F_UNION        0x01
#define CFFI_F_CHECK_FIELDS 0x02
#define CFFI_F_PACKED       0x04
#define CFFI_F_EXTERNAL     0x08
#define CFFI_F_OPAQUE       0x10

struct cffi_global_s {
    const char *name;
    void *address;
    cffi_opcode_t type_op;
    void *size_or_direct_fn;
};

struct cffi_getconst_s {
    unsigned long long value;
    const struct cffi_type_context_s *ctx;
    int gindex;
};

struct cffi_struct_union_s {
    const char *name;
    int type_index;
    int flags;
    size_t size;
    int alignment;
    int first_field_index;
    int num_fields;
};

struct cffi_field_s {
    const char *name;
    size_t field_offset;
    size_t field_size;
    cffi_opcode_t field_type_op;
};

struct cffi_enum_s {
    const char *name;
    int type_index;
    int type_prim;
    const char *enumerators;
};

struct cffi_typename_s {
    const char *name;
    int type_index;
};

struct cffi_type_context_s {
    cffi_opcode_t *types;
    const struct cffi_global_s *globals;
    const struct cffi_field_s *fields;
    const struct cffi_struct_union_s *struct_unions;
    const struct cffi_enum_s *enums;
    const struct cffi_typename_s *typenames;
    int num_globals;
    int num_struct_unions;
    int num_enums;
    int num_typenames;
    const char *const *includes;
    int num_types;
    int flags;
};

#define CFFI_ABI_DEFAULT 1

#if defined(__APPLE__)
#define CFFI_RTLD_LAZY     1
#define CFFI_RTLD_NOW      2
#define CFFI_RTLD_LOCAL    4
#define CFFI_RTLD_GLOBAL   8
#else
#define CFFI_RTLD_LAZY     1
#define CFFI_RTLD_NOW      2
#define CFFI_RTLD_LOCAL    0
#define CFFI_RTLD_GLOBAL   256
#endif

/* ---------- Core runtime objects ---------- */

typedef enum cffi_kind {
    CFFI_K_VOID = 0,
    CFFI_K_PRIMITIVE,
    CFFI_K_POINTER,
    CFFI_K_ARRAY,
    CFFI_K_STRUCT,
    CFFI_K_UNION,
    CFFI_K_ENUM,
    CFFI_K_FUNCTION
} cffi_kind;

typedef struct cffi_ctype cffi_ctype;
typedef struct cffi_cfield cffi_cfield;
typedef struct cffi_cdata cffi_cdata;
typedef struct cffi_compiled_ffi cffi_compiled_ffi;

struct cffi_cfield {
    rt_obj hdr;
    /* Exact GC-traced pointers (RT_CLS_GC_EXACT | RT_CLS_GC_PTRS(2)): */
    const char *name;
    cffi_ctype *type;
    int64_t offset;
    int64_t size;
    int32_t bitshift;
    int32_t bitsize;
};
_Static_assert(offsetof(cffi_cfield, name) == sizeof(rt_obj), "cffi_cfield.name offset");
_Static_assert(offsetof(cffi_cfield, type) == sizeof(rt_obj) + sizeof(void *), "cffi_cfield.type offset");

struct cffi_ctype {
    rt_obj hdr;
    /* Exact GC-traced rt_val slot (RT_CLS_GC_VALS(1)): cached tuple of (name, CField) pairs or None. */
    rt_val fields_cache;
    /* Exact GC-traced raw pointers (RT_CLS_GC_PTRS(8)): */
    const char *cname;
    cffi_ctype *item;
    cffi_ctype *ptr_cache;
    cffi_cfield **fields;
    cffi_ctype **args;
    cffi_ctype *result;
    const char **enum_names;
    int64_t *enum_vals;
    /* Non-GC scalar and libffi fields (not scanned): */
    ffi_type *ffi_t;
    cffi_kind kind;
    int prim_id;
    int64_t size;
    int64_t align;
    int64_t length;
    int64_t nfields;
    int64_t nargs;
    int64_t nenums;
    int is_signed;
    int is_float;
    int is_bool;
    int is_char;
    int is_wchar;
    int is_complete;
    int is_packed;
    int has_varargs;
    int abi;
    int cname_pos;
};
_Static_assert(offsetof(cffi_ctype, fields_cache) == sizeof(rt_obj), "cffi_ctype.fields_cache offset");
_Static_assert(offsetof(cffi_ctype, cname) == sizeof(rt_obj) + sizeof(rt_val), "cffi_ctype.cname offset");
_Static_assert(offsetof(cffi_ctype, enum_vals) == sizeof(rt_obj) + sizeof(rt_val) + 7u * sizeof(void *), "cffi_ctype.enum_vals offset");

struct cffi_cdata {
    rt_obj hdr;
    /* Exact GC-traced rt_val slots (RT_CLS_GC_VALS(2)): */
    rt_val keepalive;
    rt_val gc_destructor;
    /* Exact GC-traced raw pointers (RT_CLS_GC_PTRS(3)): */
    cffi_ctype *ct;
    unsigned char *data;
    void *closure_rec;
    /* Non-GC scalar fields (not scanned): */
    int64_t own_size;
    int64_t arr_len;
    int is_own;
};
_Static_assert(offsetof(cffi_cdata, keepalive) == sizeof(rt_obj), "cffi_cdata.keepalive offset");
_Static_assert(offsetof(cffi_cdata, gc_destructor) == sizeof(rt_obj) + sizeof(rt_val), "cffi_cdata.gc_destructor offset");
_Static_assert(offsetof(cffi_cdata, ct) == sizeof(rt_obj) + 2u * sizeof(rt_val), "cffi_cdata.ct offset");
_Static_assert(offsetof(cffi_cdata, closure_rec) == sizeof(rt_obj) + 2u * sizeof(rt_val) + 2u * sizeof(void *), "cffi_cdata.closure_rec offset");

typedef struct cffi_buffer_obj {
    rt_obj hdr;
    /* Exact GC-traced slots (RT_CLS_GC_VALS(1) | RT_CLS_GC_PTRS(1)): */
    rt_val keepalive;
    unsigned char *data;
    int64_t size;
} cffi_buffer_obj;
_Static_assert(offsetof(cffi_buffer_obj, keepalive) == sizeof(rt_obj), "cffi_buffer_obj.keepalive offset");
_Static_assert(offsetof(cffi_buffer_obj, data) == sizeof(rt_obj) + sizeof(rt_val), "cffi_buffer_obj.data offset");

typedef struct cffi_clib_obj {
    rt_obj hdr;
    void *handle;
    const char *path;
    int closed;
} cffi_clib_obj;

typedef struct cffi_bltn_fn_obj {
    rt_obj hdr;
    /* Exact GC-traced pointers (RT_CLS_GC_PTRS(2)): */
    cffi_ctype *ct;
    const char *name;
    void *wrapper_fn;
    void *direct_fn;
    int op_kind;
} cffi_bltn_fn_obj;
_Static_assert(offsetof(cffi_bltn_fn_obj, ct) == sizeof(rt_obj), "cffi_bltn_fn_obj.ct offset");
_Static_assert(offsetof(cffi_bltn_fn_obj, name) == sizeof(rt_obj) + sizeof(void *), "cffi_bltn_fn_obj.name offset");

struct cffi_compiled_ffi {
    rt_obj hdr;
    const struct cffi_type_context_s *ctx;
    cffi_ctype **types;
    int num_types;
    const char *mod_name;
    rt_dict *type_cache;
};

typedef struct cffi_lib_obj {
    rt_obj hdr;
    cffi_compiled_ffi *cffi;
    rt_dict *cache;
} cffi_lib_obj;

typedef struct cffi_closure_rec {
    ffi_closure *closure;
    void *code_ptr;
    ffi_cif cif;
    ffi_type **arg_ffis;
    ffi_type *ret_ffi;
    cffi_ctype *fn_ct;
    rt_val callable;
    rt_val err_val;
} cffi_closure_rec;

typedef struct cffi_handle_box {
    rt_val val;
} cffi_handle_box;

typedef struct cffi_pyobj_shim {
    int64_t ob_refcnt;
    void *ob_type;
    rt_val val;
    int32_t pool_slot;
} cffi_pyobj_shim;

/* ---------- Static state ---------- */

static rt_class cffi_ctype_class;
static rt_class cffi_cfield_class;
static rt_class cffi_cdata_base_class;
static rt_class cffi_cdata_own_class;
static rt_class cffi_buffer_class;
static rt_class cffi_clib_class;
static rt_class cffi_bltn_fn_class;
static rt_class cffi_lib_class;
static rt_class cffi_ffi_class;
static rt_class cffi_error_class;

static rt_rlock cffi_lock = RT_RLOCK_INIT;
static int cffi_errno_val;
static int cffi_classes_ready;
static int cffi_roots_ready;
static bool (*cffi_prev_buf_hook)(rt_val v, unsigned char **p, int64_t *len, int *ro);

static cffi_closure_rec **cffi_closures;
static size_t cffi_closures_len, cffi_closures_cap;
static cffi_handle_box **cffi_handles;
static size_t cffi_handles_len, cffi_handles_cap;
static rt_val cffi_prim_cache[CFFI_PRIM_COUNT];
static rt_val cffi_void_type_val;
static rt_val cffi_null_val;

#define CFFI_SHIM_POOL_INIT 256
static cffi_pyobj_shim **cffi_shim_pool;
static int32_t *cffi_shim_free;
static size_t cffi_shim_pool_cap;
static size_t cffi_shim_pool_len;
static size_t cffi_shim_free_len;
static int cffi_shim_err_flag;
static char cffi_shim_err_kind[64];
static char cffi_shim_err_msg[512];
static cffi_pyobj_shim *cffi_borrowed[256];
static int cffi_nborrowed;

#ifndef CANOPY_WITH_PYBRIDGE
extern void rt_cffi_shim_anchor(void);
extern cffi_pyobj_shim _Py_NoneStruct;
#endif

static void cffi_init_classes(void);
static cffi_ctype *cffi_make_prim(int prim_id);
static cffi_ctype *cffi_make_ptr(cffi_ctype *item);
static cffi_cdata *cffi_cdata_new(cffi_ctype *ct, unsigned char *ext_data, int64_t own_size, int is_own, rt_val keepalive);
static rt_val cffi_read_c_value(cffi_ctype *ct, const unsigned char *src, rt_val keepalive);
static void cffi_write_c_value(cffi_ctype *ct, unsigned char *dst, rt_val val, rt_val keep_owner);
static void cffi_init_buffer(cffi_ctype *ct, unsigned char *dst, int64_t dst_size, rt_val init, rt_val keep_owner);
static ffi_type *cffi_ffi_type_for(cffi_ctype *ct);
static cffi_ctype *cffi_parse_cdecl(cffi_compiled_ffi *cffi, const char *cdecl);
static rt_val cffi_eval_const_int(const struct cffi_global_s *g);
static int cffi_bsearch_global(const struct cffi_type_context_s *ctx, const char *name);

static void cffi_ensure_roots(void)
{
    if (cffi_roots_ready) return;
    cffi_roots_ready = 1;
    rt_gc_add_root(&cffi_closures, sizeof cffi_closures);
    rt_gc_add_root(&cffi_handles, sizeof cffi_handles);
    rt_gc_add_root(cffi_prim_cache, sizeof cffi_prim_cache);
    rt_gc_add_root(&cffi_void_type_val, sizeof cffi_void_type_val);
    rt_gc_add_root(&cffi_null_val, sizeof cffi_null_val);
    rt_gc_add_root(&cffi_shim_pool, sizeof cffi_shim_pool);
    rt_gc_add_root(cffi_borrowed, sizeof cffi_borrowed);
    for (int i = 0; i < CFFI_PRIM_COUNT; i++) cffi_prim_cache[i] = rt_val_none();
    cffi_void_type_val = rt_val_none();
    cffi_null_val = rt_val_none();
}

static char *cffi_strdup(const char *s)
{
    size_t n = strlen(s);
    char *p = (char *)rt_alloc_atomic(n + 1u);
    memcpy(p, s, n + 1u);
    return p;
}

static const char *cffi_str_cstr(rt_val v, const char *ctx)
{
    if (rt_val_is_str(v)) {
        const rt_str *s = rt_val_str_ptr(v);
        char *p = (char *)rt_alloc_atomic((size_t)s->len + 1u);
        if (s->len > 0) memcpy(p, s->p, (size_t)s->len);
        p[s->len] = '\0';
        return p;
    }
    const unsigned char *bp = NULL;
    int64_t bn = 0;
    if (rt_val_is_bytes(v) && by_flat(v, &bp, &bn)) {
        char *p = (char *)rt_alloc_atomic((size_t)bn + 1u);
        if (bn > 0) memcpy(p, bp, (size_t)bn);
        p[bn] = '\0';
        return p;
    }
    rt_fail_fmt("TypeError", "%s must be str or bytes, not %s", ctx, tag_name(v));
}

static int cffi_big_to_u64(rt_val v, uint64_t *out)
{
    char buf[64];
    rt_str s = rt_big_to_str(v);
    if (s.len <= 0 || s.len >= (int64_t)sizeof buf || s.p[0] == '-') return 0;
    memcpy(buf, s.p, (size_t)s.len);
    buf[s.len] = '\0';
    errno = 0;
    unsigned long long u = strtoull(buf, NULL, 10);
    if (errno != 0) return 0;
    *out = (uint64_t)u;
    return 1;
}

static int64_t cffi_to_i64(rt_val v)
{
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return (int64_t)rt_val_i48(v);
    if (rt_val_is_big(v)) {
        rt_int out = 0;
        uint64_t u = 0;
        if (rt_big_to_i64(v, &out)) return (int64_t)out;
        if (cffi_big_to_u64(v, &u)) return (int64_t)u;
        rt_fail("OverflowError", "integer too large for C type");
    }
    if (rt_val_is_obj(v)) {
        rt_val r;
        if (rt_obj_special(v, "__index__", NULL, 0, &r)) return cffi_to_i64(r);
    }
    rt_fail_fmt("TypeError", "an integer is required (got type %s)", tag_name(v));
}

static uint64_t cffi_to_u64(rt_val v)
{
    if (rt_val_is_big(v)) {
        uint64_t u = 0;
        if (cffi_big_to_u64(v, &u)) return u;
    }
    return (uint64_t)cffi_to_i64(v);
}

static double cffi_to_double(rt_val v)
{
    if (rt_val_is_float(v)) return (double)rt_val_flt(v);
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return (double)rt_val_i48(v);
    if (rt_val_is_big(v)) return rt_big_to_double(v);
    if (rt_val_is_obj(v)) {
        rt_val r;
        if (rt_obj_special(v, "__float__", NULL, 0, &r) && rt_val_is_float(r)) return (double)rt_val_flt(r);
        if (rt_obj_special(v, "__index__", NULL, 0, &r)) return (double)cffi_to_i64(r);
    }
    rt_fail_fmt("TypeError", "a float is required (got type %s)", tag_name(v));
}

static rt_val cffi_u64_to_val(uint64_t u)
{
    if (u <= (uint64_t)INT64_MAX) return rt_val_int((rt_int)u);
    return rt_big_from_u64(u, 0);
}

static int cffi_is_ctype(rt_val v)
{
    return rt_val_is_obj(v) && rt_class_is_subclass(rt_val_obj_ptr(v)->cls, &cffi_ctype_class);
}

static int cffi_is_cdata(rt_val v)
{
    return rt_val_is_obj(v) && rt_class_is_subclass(rt_val_obj_ptr(v)->cls, &cffi_cdata_base_class);
}

static int cffi_is_bltn(rt_val v)
{
    return rt_val_is_obj(v) && rt_class_is_subclass(rt_val_obj_ptr(v)->cls, &cffi_bltn_fn_class);
}

static int cffi_is_buffer(rt_val v)
{
    return rt_val_is_obj(v) && rt_class_is_subclass(rt_val_obj_ptr(v)->cls, &cffi_buffer_class);
}

static int cffi_is_pointer_like(const cffi_ctype *ct)
{
    return ct->kind == CFFI_K_POINTER || ct->kind == CFFI_K_ARRAY || ct->kind == CFFI_K_FUNCTION;
}

static rt_val cffi_utf8_val(uint32_t cp)
{
    char b[8];
    int n = 0;
    if (cp < 0x80u) { b[n++] = (char)cp; }
    else if (cp < 0x800u) { b[n++] = (char)(0xC0u | (cp >> 6)); b[n++] = (char)(0x80u | (cp & 0x3Fu)); }
    else if (cp < 0x10000u) { b[n++] = (char)(0xE0u | (cp >> 12)); b[n++] = (char)(0x80u | ((cp >> 6) & 0x3Fu)); b[n++] = (char)(0x80u | (cp & 0x3Fu)); }
    else { b[n++] = (char)(0xF0u | (cp >> 18)); b[n++] = (char)(0x80u | ((cp >> 12) & 0x3Fu)); b[n++] = (char)(0x80u | ((cp >> 6) & 0x3Fu)); b[n++] = (char)(0x80u | (cp & 0x3Fu)); }
    b[n] = '\0';
    return sys_cstr(b);
}

/* ---------- Shim PyObject pool & error bridge (called from rt_core_cffi_shim.c) ---------- */

void rt_cffi_shim_set_err(const char *kind, const char *msg)
{
    cffi_shim_err_flag = 1;
    snprintf(cffi_shim_err_kind, sizeof cffi_shim_err_kind, "%s", kind ? kind : "RuntimeError");
    snprintf(cffi_shim_err_msg, sizeof cffi_shim_err_msg, "%s", msg ? msg : "CFFI error");
}

int rt_cffi_shim_has_err(void) { return cffi_shim_err_flag; }

void rt_cffi_shim_clear_err(void)
{
    cffi_shim_err_flag = 0;
    cffi_shim_err_kind[0] = '\0';
    cffi_shim_err_msg[0] = '\0';
}

static void cffi_shim_rethrow(void)
{
    char k[64], m[512];
    if (!cffi_shim_err_flag) return;
    memcpy(k, cffi_shim_err_kind, sizeof k);
    memcpy(m, cffi_shim_err_msg, sizeof m);
    rt_cffi_shim_clear_err();
    rt_fail(k, m);
}

cffi_pyobj_shim *rt_cffi_shim_box(rt_val v)
{
    cffi_pyobj_shim *o = NULL;
#ifndef CANOPY_WITH_PYBRIDGE
    if (rt_val_is_none(v)) return &_Py_NoneStruct;
#endif
    cffi_ensure_roots();
    rt_lock_acquire(&cffi_lock);
    if (cffi_shim_free_len > 0) {
        int32_t slot = cffi_shim_free[--cffi_shim_free_len];
        o = cffi_shim_pool[slot];
        if (!o) {
            o = (cffi_pyobj_shim *)rt_alloc(sizeof(cffi_pyobj_shim));
            cffi_shim_pool[slot] = o;
        }
        o->pool_slot = slot;
    } else {
        if (cffi_shim_pool_len == cffi_shim_pool_cap) {
            size_t nc = cffi_shim_pool_cap ? cffi_shim_pool_cap * 2u : (size_t)CFFI_SHIM_POOL_INIT;
            cffi_pyobj_shim **np = (cffi_pyobj_shim **)rt_alloc(nc * sizeof(cffi_pyobj_shim *));
            int32_t *nf = (int32_t *)malloc(nc * sizeof(int32_t));
            if (!nf) { rt_lock_release(&cffi_lock); rt_fail("MemoryError", "out of memory"); }
            if (cffi_shim_pool_len > 0) memcpy(np, cffi_shim_pool, cffi_shim_pool_len * sizeof(cffi_pyobj_shim *));
            if (cffi_shim_free_len > 0) memcpy(nf, cffi_shim_free, cffi_shim_free_len * sizeof(int32_t));
            free(cffi_shim_free);
            cffi_shim_pool = np;
            cffi_shim_free = nf;
            cffi_shim_pool_cap = nc;
        }
        int32_t slot = (int32_t)cffi_shim_pool_len++;
        o = (cffi_pyobj_shim *)rt_alloc(sizeof(cffi_pyobj_shim));
        o->pool_slot = slot;
        cffi_shim_pool[slot] = o;
    }
    o->ob_refcnt = 1;
    o->ob_type = NULL;
    o->val = v;
    rt_lock_release(&cffi_lock);
    return o;
}

static rt_val cffi_shim_unbox(const cffi_pyobj_shim *o)
{
    if (!o) return rt_val_none();
    return o->val;
}

void rt_cffi_shim_dealloc(cffi_pyobj_shim *o)
{
    if (!o || o->pool_slot < 0) return;
    rt_lock_acquire(&cffi_lock);
    int32_t slot = o->pool_slot;
    o->val = rt_val_none();
    o->ob_refcnt = 0;
    if ((size_t)slot < cffi_shim_pool_cap && cffi_shim_free) cffi_shim_free[cffi_shim_free_len++] = slot;
    rt_lock_release(&cffi_lock);
}

static void cffi_shim_decref(cffi_pyobj_shim *o)
{
    if (!o || o->pool_slot < 0) return;
    if ((((uint64_t)o->ob_refcnt) & 0x80000000u) != 0u) return;
    if (--o->ob_refcnt <= 0) rt_cffi_shim_dealloc(o);
}

cffi_pyobj_shim *rt_cffi_shim_new_i64(long long v) { return rt_cffi_shim_box(rt_val_int((rt_int)v)); }
cffi_pyobj_shim *rt_cffi_shim_new_u64(unsigned long long v) { return rt_cffi_shim_box(cffi_u64_to_val((uint64_t)v)); }
cffi_pyobj_shim *rt_cffi_shim_new_f64(double v) { return rt_cffi_shim_box(rt_val_float((rt_float)v)); }
cffi_pyobj_shim *rt_cffi_shim_new_str(const char *s) { return rt_cffi_shim_box(sys_cstr(s)); }
cffi_pyobj_shim *rt_cffi_shim_bool(int v) { return rt_cffi_shim_box(rt_val_bool(v ? 1 : 0)); }
cffi_pyobj_shim *rt_cffi_shim_none(void) { return rt_cffi_shim_box(rt_val_none()); }

void *rt_cffi_shim_save(void)
{
    rt_gc_detach_guard *g = (rt_gc_detach_guard *)malloc(sizeof(rt_gc_detach_guard));
    if (g) rt_gc_detach_enter(g);
    return g;
}

void rt_cffi_shim_restore(void *state)
{
    rt_gc_detach_guard *g = (rt_gc_detach_guard *)state;
    if (!g) return;
    rt_gc_detach_leave(g);
    free(g);
}

cffi_pyobj_shim *rt_cffi_shim_import_module(const char *name)
{
    rt_val existing;
    if (!name) return NULL;
    if (rt_dict_lookup(rt_sys_modules(), sys_cstr(name), &existing)) return rt_cffi_shim_box(existing);
    rt_cffi_shim_set_err("ModuleNotFoundError", name);
    return NULL;
}

cffi_pyobj_shim *rt_cffi_shim_call_method(cffi_pyobj_shim *obj, const char *name, cffi_pyobj_shim **args, int nargs)
{
    rt_val rargs[16];
    if (!obj || !name) {
        rt_cffi_shim_set_err("TypeError", "invalid PyObject_CallMethod");
        return NULL;
    }
    rt_val recv = cffi_shim_unbox(obj);
    rt_val fn = rt_val_getattr_default(recv, rt_name_c(name), rt_val_dummy());
    if (rt_val_is_dummy(fn)) {
        rt_cffi_shim_set_err("AttributeError", name);
        return NULL;
    }
    for (int i = 0; i < nargs && i < 16; i++) rargs[i] = cffi_shim_unbox(args[i]);
    return rt_cffi_shim_box(rt_val_call(fn, rargs, (int64_t)nargs));
}

int rt_cffi_shim_unpack_tuple(cffi_pyobj_shim *tup, const char *name, int64_t min_n, int64_t max_n, cffi_pyobj_shim **out, int64_t *got_out)
{
    if (!tup || !rt_val_is_tuple(tup->val)) {
        rt_cffi_shim_set_err("TypeError", "expected tuple");
        return 0;
    }
    rt_tuple *t = rt_val_tuple_ptr(tup->val);
    if (t->len < min_n || t->len > max_n) {
        char buf[256];
        snprintf(buf, sizeof buf, "%s() takes %lld to %lld arguments (%lld given)",
                 name ? name : "function", (long long)min_n, (long long)max_n, (long long)t->len);
        rt_cffi_shim_set_err("TypeError", buf);
        return 0;
    }
    *got_out = t->len;
    for (int64_t i = 0; i < t->len; i++) {
        cffi_pyobj_shim *b = rt_cffi_shim_box(t->items[i]);
        out[i] = b;
        if (b->pool_slot >= 0 && cffi_nborrowed < (int)(sizeof cffi_borrowed / sizeof cffi_borrowed[0])) cffi_borrowed[cffi_nborrowed++] = b;
    }
    return 1;
}

double rt_cffi_shim_as_double(cffi_pyobj_shim *o)
{
    if (!o) { rt_cffi_shim_set_err("TypeError", "must be real number"); return -1.0; }
    rt_val v = o->val;
    if (rt_val_is_float(v)) return (double)rt_val_flt(v);
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return (double)rt_val_i48(v);
    if (rt_val_is_big(v)) return rt_big_to_double(v);
    rt_cffi_shim_set_err("TypeError", "must be real number");
    return -1.0;
}

long long rt_cffi_shim_as_i64(cffi_pyobj_shim *o)
{
    if (!o) { rt_cffi_shim_set_err("TypeError", "an integer is required"); return -1; }
    rt_val v = o->val;
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return (long long)rt_val_i48(v);
    if (rt_val_is_big(v)) {
        rt_int s = 0;
        uint64_t u = 0;
        if (rt_big_to_i64(v, &s)) return (long long)s;
        if (cffi_big_to_u64(v, &u)) return (long long)u;
        rt_cffi_shim_set_err("OverflowError", "Python int too large to convert to C long long");
        return -1;
    }
    rt_cffi_shim_set_err("TypeError", "an integer is required");
    return -1;
}

unsigned long long rt_cffi_shim_as_u64(cffi_pyobj_shim *o)
{
    if (!o) { rt_cffi_shim_set_err("TypeError", "an integer is required"); return (unsigned long long)-1; }
    rt_val v = o->val;
    if (rt_val_is_big(v)) {
        uint64_t u = 0;
        if (cffi_big_to_u64(v, &u)) return (unsigned long long)u;
        rt_cffi_shim_set_err("OverflowError", "Python int too large to convert to C unsigned long long");
        return (unsigned long long)-1;
    }
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return (unsigned long long)rt_val_i48(v);
    rt_cffi_shim_set_err("TypeError", "an integer is required");
    return (unsigned long long)-1;
}

/* ---------- Primitive table & CType construction ---------- */

typedef struct cffi_prim_desc {
    const char *name;
    int64_t size;
    int64_t align;
    int is_signed;
    int is_float;
    int is_bool;
    int is_char;
    int is_wchar;
} cffi_prim_desc;

#define CFFI_INT_T(T) (int64_t)sizeof(T), (int64_t)_Alignof(T)

static cffi_prim_desc cffi_prim_info(int pid)
{
    cffi_prim_desc d;
    memset(&d, 0, sizeof d);
    d.name = "int"; d.size = CFFI_INT_T(int); d.is_signed = 1;
    switch (pid) {
    case CFFI_PRIM_VOID:        d.name = "void"; d.size = -1; d.align = 1; d.is_signed = 0; break;
    case CFFI_PRIM_BOOL:        d.name = "_Bool"; d.size = CFFI_INT_T(_Bool); d.is_bool = 1; d.is_signed = 0; break;
    case CFFI_PRIM_CHAR:        d.name = "char"; d.size = 1; d.align = 1; d.is_char = 1; d.is_signed = (((char)-1) < 0); break;
    case CFFI_PRIM_SCHAR:       d.name = "signed char"; d.size = 1; d.align = 1; break;
    case CFFI_PRIM_UCHAR:       d.name = "unsigned char"; d.size = 1; d.align = 1; d.is_signed = 0; break;
    case CFFI_PRIM_SHORT:       d.name = "short"; d.size = CFFI_INT_T(short); break;
    case CFFI_PRIM_USHORT:      d.name = "unsigned short"; d.size = CFFI_INT_T(unsigned short); d.is_signed = 0; break;
    case CFFI_PRIM_INT:         break;
    case CFFI_PRIM_UINT:        d.name = "unsigned int"; d.size = CFFI_INT_T(unsigned int); d.is_signed = 0; break;
    case CFFI_PRIM_LONG:        d.name = "long"; d.size = CFFI_INT_T(long); break;
    case CFFI_PRIM_ULONG:       d.name = "unsigned long"; d.size = CFFI_INT_T(unsigned long); d.is_signed = 0; break;
    case CFFI_PRIM_LONGLONG:    d.name = "long long"; d.size = CFFI_INT_T(long long); break;
    case CFFI_PRIM_ULONGLONG:   d.name = "unsigned long long"; d.size = CFFI_INT_T(unsigned long long); d.is_signed = 0; break;
    case CFFI_PRIM_FLOAT:       d.name = "float"; d.size = CFFI_INT_T(float); d.is_float = 1; d.is_signed = 0; break;
    case CFFI_PRIM_DOUBLE:      d.name = "double"; d.size = CFFI_INT_T(double); d.is_float = 1; d.is_signed = 0; break;
    case CFFI_PRIM_LONGDOUBLE:  d.name = "long double"; d.size = CFFI_INT_T(long double); d.is_float = 1; d.is_signed = 0; break;
    case CFFI_PRIM_WCHAR:       d.name = "wchar_t"; d.size = CFFI_INT_T(wchar_t); d.is_wchar = 1; break;
    case CFFI_PRIM_INT8:        d.name = "int8_t"; d.size = 1; d.align = 1; break;
    case CFFI_PRIM_UINT8:       d.name = "uint8_t"; d.size = 1; d.align = 1; d.is_signed = 0; break;
    case CFFI_PRIM_INT16:       d.name = "int16_t"; d.size = 2; d.align = 2; break;
    case CFFI_PRIM_UINT16:      d.name = "uint16_t"; d.size = 2; d.align = 2; d.is_signed = 0; break;
    case CFFI_PRIM_INT32:       d.name = "int32_t"; d.size = 4; d.align = 4; break;
    case CFFI_PRIM_UINT32:      d.name = "uint32_t"; d.size = 4; d.align = 4; d.is_signed = 0; break;
    case CFFI_PRIM_INT64:       d.name = "int64_t"; d.size = 8; d.align = 8; break;
    case CFFI_PRIM_UINT64:      d.name = "uint64_t"; d.size = 8; d.align = 8; d.is_signed = 0; break;
    case CFFI_PRIM_INTPTR:      d.name = "intptr_t"; d.size = CFFI_INT_T(intptr_t); break;
    case CFFI_PRIM_UINTPTR:     d.name = "uintptr_t"; d.size = CFFI_INT_T(uintptr_t); d.is_signed = 0; break;
    case CFFI_PRIM_PTRDIFF:     d.name = "ptrdiff_t"; d.size = CFFI_INT_T(ptrdiff_t); break;
    case CFFI_PRIM_SIZE:        d.name = "size_t"; d.size = CFFI_INT_T(size_t); d.is_signed = 0; break;
    case CFFI_PRIM_SSIZE:       d.name = "ssize_t"; d.size = CFFI_INT_T(ptrdiff_t); break;
    case CFFI_PRIM_INTMAX:      d.name = "intmax_t"; d.size = CFFI_INT_T(intmax_t); break;
    case CFFI_PRIM_UINTMAX:     d.name = "uintmax_t"; d.size = CFFI_INT_T(uintmax_t); d.is_signed = 0; break;
    case CFFI_PRIM_CHAR16:      d.name = "char16_t"; d.size = 2; d.align = 2; d.is_wchar = 1; d.is_signed = 0; break;
    case CFFI_PRIM_CHAR32:      d.name = "char32_t"; d.size = 4; d.align = 4; d.is_wchar = 1; d.is_signed = 0; break;
    default:                    break;
    }
    if (d.align <= 0) d.align = (d.size > 0) ? d.size : 1;
    return d;
}

typedef struct cffi_prim_name {
    const char *name;
    int pid;
} cffi_prim_name;

static const cffi_prim_name cffi_prim_names[] = {
    { "void", CFFI_PRIM_VOID }, { "_Bool", CFFI_PRIM_BOOL }, { "bool", CFFI_PRIM_BOOL },
    { "char", CFFI_PRIM_CHAR }, { "signed char", CFFI_PRIM_SCHAR }, { "unsigned char", CFFI_PRIM_UCHAR },
    { "short", CFFI_PRIM_SHORT }, { "short int", CFFI_PRIM_SHORT }, { "signed short", CFFI_PRIM_SHORT },
    { "unsigned short", CFFI_PRIM_USHORT }, { "unsigned short int", CFFI_PRIM_USHORT },
    { "int", CFFI_PRIM_INT }, { "signed", CFFI_PRIM_INT }, { "signed int", CFFI_PRIM_INT },
    { "unsigned int", CFFI_PRIM_UINT }, { "unsigned", CFFI_PRIM_UINT },
    { "long", CFFI_PRIM_LONG }, { "long int", CFFI_PRIM_LONG }, { "signed long", CFFI_PRIM_LONG },
    { "unsigned long", CFFI_PRIM_ULONG }, { "unsigned long int", CFFI_PRIM_ULONG },
    { "long long", CFFI_PRIM_LONGLONG }, { "long long int", CFFI_PRIM_LONGLONG }, { "signed long long", CFFI_PRIM_LONGLONG },
    { "unsigned long long", CFFI_PRIM_ULONGLONG }, { "unsigned long long int", CFFI_PRIM_ULONGLONG },
    { "float", CFFI_PRIM_FLOAT }, { "double", CFFI_PRIM_DOUBLE }, { "long double", CFFI_PRIM_LONGDOUBLE },
    { "wchar_t", CFFI_PRIM_WCHAR }, { "char16_t", CFFI_PRIM_CHAR16 }, { "char32_t", CFFI_PRIM_CHAR32 },
    { "int8_t", CFFI_PRIM_INT8 }, { "uint8_t", CFFI_PRIM_UINT8 }, { "int16_t", CFFI_PRIM_INT16 }, { "uint16_t", CFFI_PRIM_UINT16 },
    { "int32_t", CFFI_PRIM_INT32 }, { "uint32_t", CFFI_PRIM_UINT32 }, { "int64_t", CFFI_PRIM_INT64 }, { "uint64_t", CFFI_PRIM_UINT64 },
    { "intptr_t", CFFI_PRIM_INTPTR }, { "uintptr_t", CFFI_PRIM_UINTPTR }, { "ptrdiff_t", CFFI_PRIM_PTRDIFF },
    { "size_t", CFFI_PRIM_SIZE }, { "ssize_t", CFFI_PRIM_SSIZE }, { "intmax_t", CFFI_PRIM_INTMAX }, { "uintmax_t", CFFI_PRIM_UINTMAX },
};

static int cffi_prim_id_from_name(const char *name)
{
    for (size_t i = 0; i < sizeof cffi_prim_names / sizeof cffi_prim_names[0]; i++) {
        if (strcmp(name, cffi_prim_names[i].name) == 0) return cffi_prim_names[i].pid;
    }
    return -1;
}

static cffi_ctype *cffi_ctype_alloc(cffi_kind kind)
{
    cffi_ctype *ct = (cffi_ctype *)rt_obj_new(&cffi_ctype_class, sizeof(cffi_ctype));
    ct->fields_cache = rt_val_none();
    ct->kind = kind;
    ct->size = -1;
    ct->align = 1;
    ct->length = -1;
    ct->abi = CFFI_ABI_DEFAULT;
    ct->cname = "";
    ct->cname_pos = 0;
    return ct;
}

/* Insert `insert` into the C type name at its declarator position (e.g. "int" + "*" -> "int *"). */
static char *cffi_format_cname(const cffi_ctype *ct, const char *insert, int *out_pos)
{
    const char *base = ct->cname ? ct->cname : "";
    size_t blen = strlen(base);
    size_t pos = (ct->cname_pos < 0 || (size_t)ct->cname_pos > blen) ? blen : (size_t)ct->cname_pos;
    size_t ilen = strlen(insert);
    int need_space = (ilen > 0 && pos > 0 && base[pos - 1] != ' ' && base[pos - 1] != '*' && base[pos - 1] != '(' &&
                      insert[0] != '[' && insert[0] != ')' && insert[0] != '*' && insert[0] != ' ' && insert[0] != '(');
    char *out = (char *)rt_alloc_atomic(blen + ilen + 2u);
    size_t k = 0;
    if (pos > 0) { memcpy(out + k, base, pos); k += pos; }
    if (need_space) out[k++] = ' ';
    if (ilen > 0) { memcpy(out + k, insert, ilen); k += ilen; }
    if (out_pos) *out_pos = (int)k;
    if (pos < blen) { memcpy(out + k, base + pos, blen - pos); k += blen - pos; }
    out[k] = '\0';
    return out;
}

static cffi_ctype *cffi_make_void(void)
{
    cffi_ensure_roots();
    if (!rt_val_is_none(cffi_void_type_val)) return (cffi_ctype *)rt_val_obj_ptr(cffi_void_type_val);
    cffi_ctype *ct = cffi_ctype_alloc(CFFI_K_VOID);
    ct->prim_id = CFFI_PRIM_VOID;
    ct->cname = "void";
    ct->cname_pos = 4;
    ct->is_complete = 1;
    cffi_void_type_val = rt_val_obj(&ct->hdr);
    return ct;
}

static cffi_ctype *cffi_make_prim(int pid)
{
    cffi_ensure_roots();
    if (pid == CFFI_PRIM_VOID) return cffi_make_void();
    if (pid >= 0 && pid < CFFI_PRIM_COUNT && !rt_val_is_none(cffi_prim_cache[pid])) {
        return (cffi_ctype *)rt_val_obj_ptr(cffi_prim_cache[pid]);
    }
    cffi_prim_desc d = cffi_prim_info(pid);
    cffi_ctype *ct = cffi_ctype_alloc(CFFI_K_PRIMITIVE);
    ct->prim_id = pid;
    ct->size = d.size;
    ct->align = d.align;
    ct->is_signed = d.is_signed;
    ct->is_float = d.is_float;
    ct->is_bool = d.is_bool;
    ct->is_char = d.is_char;
    ct->is_wchar = d.is_wchar;
    ct->is_complete = 1;
    ct->cname = d.name;
    ct->cname_pos = (int)strlen(d.name);
    if (pid >= 0 && pid < CFFI_PRIM_COUNT) cffi_prim_cache[pid] = rt_val_obj(&ct->hdr);
    return ct;
}

static cffi_ctype *cffi_make_ptr(cffi_ctype *item)
{
    if (item->ptr_cache) return item->ptr_cache;
    cffi_ctype *ct = cffi_ctype_alloc(CFFI_K_POINTER);
    int pos = 0;
    ct->size = (int64_t)sizeof(void *);
    ct->align = (int64_t)_Alignof(void *);
    ct->item = item;
    ct->is_complete = 1;
    if (item->kind == CFFI_K_FUNCTION) {
        ct->cname = item->cname;
        ct->cname_pos = item->cname_pos;
    } else if (item->kind == CFFI_K_ARRAY) {
        ct->cname = cffi_format_cname(item, "(*)", &pos);
        ct->cname_pos = pos - 1;
    } else if (item->kind == CFFI_K_POINTER) {
        ct->cname = cffi_format_cname(item, " *", &pos);
        ct->cname_pos = pos;
    } else {
        ct->cname = cffi_format_cname(item, " *", &pos);
        ct->cname_pos = pos;
    }
    rt_gc_wb(ct);
    item->ptr_cache = ct;
    rt_gc_wb(&item->ptr_cache);
    return ct;
}

static cffi_ctype *cffi_make_arr(cffi_ctype *item, int64_t length)
{
    cffi_ctype *ct = cffi_ctype_alloc(CFFI_K_ARRAY);
    char brk[64];
    int pos = 0;
    ct->item = item;
    ct->length = length;
    ct->align = item->align;
    ct->is_complete = (length >= 0 && item->size >= 0);
    ct->size = (length >= 0 && item->size >= 0) ? item->size * length : -1;
    if (length >= 0) snprintf(brk, sizeof brk, "[%lld]", (long long)length);
    else snprintf(brk, sizeof brk, "[]");
    ct->cname = cffi_format_cname(item, brk, &pos);
    ct->cname_pos = pos - (int)strlen(brk);
    rt_gc_wb(ct);
    return ct;
}

static cffi_ctype *cffi_make_func(cffi_ctype **args, int64_t nargs, cffi_ctype *res, int has_varargs, int abi)
{
    cffi_ctype *ct = cffi_ctype_alloc(CFFI_K_FUNCTION);
    char tail[1024];
    size_t tl = 0;
    int pos = 0;
    ct->size = (int64_t)sizeof(void *);
    ct->align = (int64_t)_Alignof(void *);
    ct->nargs = nargs;
    if (nargs > 0) {
        ct->args = (cffi_ctype **)rt_alloc_kind((size_t)nargs * sizeof(cffi_ctype *), RT_GCK_PTRS);
        memcpy(ct->args, args, (size_t)nargs * sizeof(cffi_ctype *));
        rt_gc_wb_buf_range(ct->args, (size_t)nargs * sizeof(cffi_ctype *), ct->args, (size_t)nargs * sizeof(cffi_ctype *));
    }
    ct->result = res ? res : cffi_make_void();
    ct->has_varargs = has_varargs ? 1 : 0;
    ct->abi = abi ? abi : CFFI_ABI_DEFAULT;
    ct->is_complete = 1;
    tl += (size_t)snprintf(tail + tl, sizeof tail - tl, "(*)(");
    for (int64_t i = 0; i < nargs && tl < sizeof tail - 64u; i++) {
        tl += (size_t)snprintf(tail + tl, sizeof tail - tl, "%s%s", i > 0 ? ", " : "", args[i]->cname);
    }
    if (has_varargs && tl < sizeof tail - 16u) tl += (size_t)snprintf(tail + tl, sizeof tail - tl, "%s...", nargs > 0 ? ", " : "");
    if (tl < sizeof tail - 2u) snprintf(tail + tl, sizeof tail - tl, ")");
    ct->cname = cffi_format_cname(ct->result, tail, &pos);
    ct->cname_pos = pos - (int)strlen(tail) + 2;
    rt_gc_wb(ct);
    return ct;
}

static cffi_ctype *cffi_make_struct_or_union(const char *name, int is_union)
{
    cffi_ctype *ct = cffi_ctype_alloc(is_union ? CFFI_K_UNION : CFFI_K_STRUCT);
    ct->cname = cffi_strdup(name);
    ct->cname_pos = (int)strlen(ct->cname);
    rt_gc_wb(ct);
    return ct;
}

static cffi_ctype *cffi_make_enum(const char *name, const char **enames, const int64_t *evals, int64_t nenums, cffi_ctype *basetype)
{
    cffi_ctype *ct = cffi_ctype_alloc(CFFI_K_ENUM);
    ct->cname = cffi_strdup(name);
    ct->cname_pos = (int)strlen(ct->cname);
    ct->prim_id = basetype ? basetype->prim_id : CFFI_PRIM_INT;
    ct->size = basetype ? basetype->size : (int64_t)sizeof(int);
    ct->align = basetype ? basetype->align : (int64_t)_Alignof(int);
    ct->is_signed = basetype ? basetype->is_signed : 1;
    ct->is_complete = 1;
    ct->nenums = nenums;
    if (nenums > 0) {
        ct->enum_names = (const char **)rt_alloc_kind((size_t)nenums * sizeof(const char *), RT_GCK_PTRS);
        ct->enum_vals = (int64_t *)rt_alloc_atomic((size_t)nenums * sizeof(int64_t));
        memcpy((void *)ct->enum_names, enames, (size_t)nenums * sizeof(const char *));
        memcpy(ct->enum_vals, evals, (size_t)nenums * sizeof(int64_t));
        rt_gc_wb_buf_range((void *)ct->enum_names, (size_t)nenums * sizeof(const char *), (void *)ct->enum_names, (size_t)nenums * sizeof(const char *));
    }
    rt_gc_wb(ct);
    return ct;
}

/* ---------- libffi type mapping ---------- */

static size_t cffi_ffi_count_flat(cffi_ctype *ct)
{
    if (ct->kind == CFFI_K_ARRAY) {
        if (ct->length <= 0) return 0;
        return (size_t)ct->length * cffi_ffi_count_flat(ct->item);
    }
    return 1u;
}

static void cffi_ffi_fill_flat(cffi_ctype *ct, ffi_type **out, size_t *pos)
{
    if (ct->kind == CFFI_K_ARRAY) {
        for (int64_t i = 0; i < ct->length; i++) cffi_ffi_fill_flat(ct->item, out, pos);
        return;
    }
    out[(*pos)++] = cffi_ffi_type_for(ct);
}

static ffi_type *cffi_ffi_opaque_struct(int64_t size, int64_t align)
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

static ffi_type *cffi_ffi_type_for(cffi_ctype *ct)
{
    if (!ct) return &ffi_type_pointer;
    switch (ct->kind) {
    case CFFI_K_VOID: return &ffi_type_void;
    case CFFI_K_POINTER:
    case CFFI_K_ARRAY:
    case CFFI_K_FUNCTION:
        return &ffi_type_pointer;
    case CFFI_K_PRIMITIVE:
    case CFFI_K_ENUM:
        if (ct->is_float) {
            if (ct->prim_id == CFFI_PRIM_FLOAT) return &ffi_type_float;
            if (ct->prim_id == CFFI_PRIM_DOUBLE) return &ffi_type_double;
            return &ffi_type_longdouble;
        }
        if (ct->size == 1) return ct->is_signed ? &ffi_type_sint8 : &ffi_type_uint8;
        if (ct->size == 2) return ct->is_signed ? &ffi_type_sint16 : &ffi_type_uint16;
        if (ct->size == 4) return ct->is_signed ? &ffi_type_sint32 : &ffi_type_uint32;
        return ct->is_signed ? &ffi_type_sint64 : &ffi_type_uint64;
    case CFFI_K_UNION:
        if (!ct->ffi_t) ct->ffi_t = cffi_ffi_opaque_struct(ct->size, ct->align);
        return ct->ffi_t;
    case CFFI_K_STRUCT: {
        if (ct->ffi_t) return ct->ffi_t;
        int use_opaque = ct->is_packed;
        size_t total = 0;
        for (int64_t i = 0; i < ct->nfields && !use_opaque; i++) {
            if (ct->fields[i]->bitsize >= 0) { use_opaque = 1; break; }
            total += cffi_ffi_count_flat(ct->fields[i]->type);
        }
        if (use_opaque || total == 0) {
            ct->ffi_t = cffi_ffi_opaque_struct(ct->size, ct->align);
        } else {
            ffi_type *ft = (ffi_type *)malloc(sizeof(ffi_type));
            ffi_type **elems = (ffi_type **)malloc((total + 1u) * sizeof(ffi_type *));
            size_t pos = 0;
            if (!ft || !elems) rt_fail("MemoryError", "out of memory");
            for (int64_t i = 0; i < ct->nfields; i++) cffi_ffi_fill_flat(ct->fields[i]->type, elems, &pos);
            elems[pos] = NULL;
            ft->size = 0;
            ft->alignment = 0;
            ft->type = FFI_TYPE_STRUCT;
            ft->elements = elems;
            ct->ffi_t = ft;
        }
        return ct->ffi_t;
    }
    }
    return &ffi_type_pointer;
}

/* ---------- CData allocation, read/write, initialization ---------- */

static cffi_cdata *cffi_cdata_new(cffi_ctype *ct, unsigned char *ext_data, int64_t own_size, int is_own, rt_val keepalive)
{
    rt_class *cls = is_own ? &cffi_cdata_own_class : &cffi_cdata_base_class;
    unsigned char *data_ptr = ext_data;
    int64_t final_own_size = own_size;
    if (!ext_data && is_own) {
        int64_t sz = own_size >= 0 ? own_size : (ct->size >= 0 ? ct->size : 0);
        size_t alloc_sz = sz > 0 ? (size_t)sz : 1u;
        data_ptr = (unsigned char *)rt_alloc_atomic(alloc_sz);
        memset(data_ptr, 0, alloc_sz);
        final_own_size = sz;
    }
    cffi_cdata *cd = (cffi_cdata *)rt_obj_new(cls, sizeof(cffi_cdata));
    cd->ct = ct;
    cd->data = data_ptr;
    cd->is_own = is_own;
    cd->keepalive = keepalive;
    cd->gc_destructor = rt_val_none();
    cd->own_size = final_own_size;
    cd->arr_len = (ct->kind == CFFI_K_ARRAY) ? ct->length : -1;
    if (ct->kind == CFFI_K_ARRAY && ct->length < 0 && ct->item && ct->item->size > 0 && cd->own_size >= 0) {
        cd->arr_len = cd->own_size / ct->item->size;
    }
    return cd;
}

static rt_val cffi_cdata_val(cffi_cdata *cd) { return rt_val_obj(&cd->hdr); }

static void cffi_keep_ref(rt_val owner, rt_val ref)
{
    if (!cffi_is_cdata(owner) || rt_val_is_none(ref)) return;
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(owner);
    if (rt_val_is_none(cd->keepalive)) {
        cd->keepalive = ref;
        rt_gc_wb_val(&cd->keepalive, ref);
    } else if (rt_val_is_list(cd->keepalive)) {
        rt_list_append(rt_val_list_ptr(cd->keepalive), ref);
    } else {
        rt_list *lst = rt_list_new();
        rt_list_append(lst, cd->keepalive);
        rt_list_append(lst, ref);
        cd->keepalive = rt_val_list(lst);
        rt_gc_wb_val(&cd->keepalive, cd->keepalive);
    }
}

static rt_val cffi_read_int_bytes(const unsigned char *src, int64_t size, int is_signed)
{
    if (is_signed) {
        if (size == 1) { int8_t v; memcpy(&v, src, 1); return rt_val_int((rt_int)v); }
        if (size == 2) { int16_t v; memcpy(&v, src, 2); return rt_val_int((rt_int)v); }
        if (size == 4) { int32_t v; memcpy(&v, src, 4); return rt_val_int((rt_int)v); }
        int64_t v; memcpy(&v, src, 8); return rt_val_int((rt_int)v);
    }
    if (size == 1) { uint8_t v; memcpy(&v, src, 1); return rt_val_int((rt_int)v); }
    if (size == 2) { uint16_t v; memcpy(&v, src, 2); return rt_val_int((rt_int)v); }
    if (size == 4) { uint32_t v; memcpy(&v, src, 4); return rt_val_int((rt_int)v); }
    uint64_t v; memcpy(&v, src, 8); return cffi_u64_to_val(v);
}

static rt_val cffi_read_c_value(cffi_ctype *ct, const unsigned char *src, rt_val keepalive)
{
    switch (ct->kind) {
    case CFFI_K_VOID:
        return rt_val_none();
    case CFFI_K_PRIMITIVE:
        if (ct->is_bool) {
            _Bool b; memcpy(&b, src, sizeof b);
            return rt_val_bool(b != 0);
        }
        if (ct->is_char) return rt_bytes_from(src, 1);
        if (ct->is_wchar) {
            uint32_t cp = 0;
            if (ct->size == 2) { uint16_t u; memcpy(&u, src, 2); cp = u; }
            else { memcpy(&cp, src, 4); }
            return cffi_utf8_val(cp);
        }
        if (ct->is_float) {
            if (ct->prim_id == CFFI_PRIM_FLOAT) { float f; memcpy(&f, src, sizeof f); return rt_val_float((rt_float)f); }
            if (ct->prim_id == CFFI_PRIM_DOUBLE) { double d; memcpy(&d, src, sizeof d); return rt_val_float((rt_float)d); }
            long double ld; memcpy(&ld, src, sizeof ld); return rt_val_float((rt_float)ld);
        }
        return cffi_read_int_bytes(src, ct->size, ct->is_signed);
    case CFFI_K_ENUM:
        return cffi_read_int_bytes(src, ct->size, ct->is_signed);
    case CFFI_K_POINTER:
    case CFFI_K_FUNCTION: {
        void *p = NULL;
        memcpy(&p, src, sizeof p);
        return cffi_cdata_val(cffi_cdata_new(ct, (unsigned char *)p, 0, 0, keepalive));
    }
    case CFFI_K_ARRAY:
    case CFFI_K_STRUCT:
    case CFFI_K_UNION:
        return cffi_cdata_val(cffi_cdata_new(ct, (unsigned char *)(uintptr_t)src, ct->size, 0, keepalive));
    }
    return rt_val_none();
}

static unsigned char *cffi_extract_ptr(rt_val val, cffi_ctype *expected_ptr_ct, rt_val keep_owner)
{
    const unsigned char *bp = NULL;
    int64_t bn = 0;
    if (rt_val_is_none(val)) return NULL;
    if (cffi_is_cdata(val)) {
        cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(val);
        if (cffi_is_pointer_like(cd->ct)) {
            cffi_keep_ref(keep_owner, val);
            return cd->data;
        }
    }
    if (cffi_is_bltn(val)) return (unsigned char *)((cffi_bltn_fn_obj *)rt_val_obj_ptr(val))->direct_fn;
    if ((rt_val_is_bytes(val) || rt_val_is_bytearray(val)) && expected_ptr_ct &&
        expected_ptr_ct->kind == CFFI_K_POINTER && expected_ptr_ct->item &&
        (expected_ptr_ct->item->is_char || expected_ptr_ct->item->kind == CFFI_K_VOID ||
         (expected_ptr_ct->item->kind == CFFI_K_PRIMITIVE && expected_ptr_ct->item->size == 1)) &&
        by_flat(val, &bp, &bn)) {
        unsigned char *nb = (unsigned char *)rt_alloc((size_t)bn + 1u);
        if (bn > 0) memcpy(nb, bp, (size_t)bn);
        nb[bn] = '\0';
        cffi_keep_ref(keep_owner, val);
        return nb;
    }
    if (rt_val_is_int(val) || rt_val_is_bool(val) || rt_val_is_big(val)) return (unsigned char *)(uintptr_t)cffi_to_u64(val);
    rt_fail_fmt("TypeError", "initializer for ctype '%s' must be a cdata pointer, not %s",
                expected_ptr_ct ? expected_ptr_ct->cname : "void *", tag_name(val));
}

static void cffi_write_int_bytes(unsigned char *dst, int64_t size, uint64_t uv)
{
    if (size == 1) { uint8_t v = (uint8_t)uv; memcpy(dst, &v, 1); }
    else if (size == 2) { uint16_t v = (uint16_t)uv; memcpy(dst, &v, 2); }
    else if (size == 4) { uint32_t v = (uint32_t)uv; memcpy(dst, &v, 4); }
    else { memcpy(dst, &uv, 8); }
}

static uint32_t cffi_first_cp(rt_val val)
{
    const rt_str *s = rt_val_str_ptr(val);
    int step = 0;
    return (s->len > 0) ? u8_decode((const unsigned char *)s->p, &step) : 0u;
}

static void cffi_write_c_value(cffi_ctype *ct, unsigned char *dst, rt_val val, rt_val keep_owner)
{
    const unsigned char *bp = NULL;
    int64_t bn = 0;
    switch (ct->kind) {
    case CFFI_K_VOID:
        return;
    case CFFI_K_PRIMITIVE:
        if (ct->is_bool) {
            _Bool b = rt_val_truthy(val) ? 1 : 0;
            memcpy(dst, &b, sizeof b);
            return;
        }
        if (ct->is_char) {
            if ((rt_val_is_bytes(val) || rt_val_is_bytearray(val)) && by_flat(val, &bp, &bn)) {
                if (bn != 1) rt_fail("TypeError", "initializer for ctype 'char' must be a bytes of length 1");
                dst[0] = bp[0];
                return;
            }
            if (rt_val_is_int(val) || rt_val_is_bool(val)) { dst[0] = (unsigned char)cffi_to_i64(val); return; }
            rt_fail_fmt("TypeError", "initializer for ctype 'char' must be bytes of length 1, not %s", tag_name(val));
        }
        if (ct->is_wchar) {
            uint32_t cp = rt_val_is_str(val) ? cffi_first_cp(val) : (uint32_t)cffi_to_u64(val);
            cffi_write_int_bytes(dst, ct->size, cp);
            return;
        }
        if (ct->is_float) {
            double d = cffi_to_double(val);
            if (ct->prim_id == CFFI_PRIM_FLOAT) { float f = (float)d; memcpy(dst, &f, sizeof f); }
            else if (ct->prim_id == CFFI_PRIM_DOUBLE) { memcpy(dst, &d, sizeof d); }
            else { long double ld = (long double)d; memcpy(dst, &ld, sizeof ld); }
            return;
        }
        if (ct->is_signed) cffi_write_int_bytes(dst, ct->size, (uint64_t)cffi_to_i64(val));
        else cffi_write_int_bytes(dst, ct->size, cffi_to_u64(val));
        return;
    case CFFI_K_ENUM: {
        int64_t iv = 0;
        if (rt_val_is_str(val)) {
            const char *s = cffi_str_cstr(val, "enum value");
            int found = 0;
            for (int64_t i = 0; i < ct->nenums; i++) {
                if (strcmp(ct->enum_names[i], s) == 0) { iv = ct->enum_vals[i]; found = 1; break; }
            }
            if (!found) rt_fail_fmt("ValueError", "unknown enum value '%s'", s);
        } else {
            iv = cffi_to_i64(val);
        }
        cffi_write_int_bytes(dst, ct->size, (uint64_t)iv);
        return;
    }
    case CFFI_K_POINTER:
    case CFFI_K_FUNCTION: {
        void *p = cffi_extract_ptr(val, ct, keep_owner);
        memcpy(dst, &p, sizeof p);
        return;
    }
    case CFFI_K_ARRAY:
    case CFFI_K_STRUCT:
    case CFFI_K_UNION:
        cffi_init_buffer(ct, dst, ct->size, val, keep_owner);
        return;
    }
}

static void cffi_init_buffer(cffi_ctype *ct, unsigned char *dst, int64_t dst_size, rt_val init, rt_val keep_owner)
{
    const unsigned char *bp = NULL;
    int64_t bn = 0;
    if (rt_val_is_none(init)) return;
    if (cffi_is_cdata(init) && (ct->kind == CFFI_K_STRUCT || ct->kind == CFFI_K_UNION)) {
        cffi_cdata *src = (cffi_cdata *)rt_val_obj_ptr(init);
        if (src->ct == ct || (src->ct->size == ct->size && src->ct->kind == ct->kind)) {
            if (ct->size > 0) memcpy(dst, src->data, (size_t)ct->size);
            cffi_keep_ref(keep_owner, init);
            return;
        }
    }
    if (ct->kind == CFFI_K_ARRAY) {
        cffi_ctype *elem = ct->item;
        if ((rt_val_is_bytes(init) || rt_val_is_bytearray(init)) && elem->is_char && by_flat(init, &bp, &bn)) {
            int64_t m = (dst_size >= 0 && bn > dst_size) ? dst_size : bn;
            if (m > 0) memcpy(dst, bp, (size_t)m);
            return;
        }
        if (rt_val_is_str(init) && elem->is_wchar) {
            const rt_str *s = rt_val_str_ptr(init);
            int64_t pos = 0, idx = 0;
            int64_t cap = (elem->size > 0 && dst_size >= 0) ? (dst_size / elem->size) : 0;
            while (pos < s->len && idx < cap) {
                int step = 0;
                uint32_t cp = u8_decode((const unsigned char *)s->p + pos, &step);
                if (step <= 0) step = 1;
                pos += step;
                cffi_write_int_bytes(dst + idx * elem->size, elem->size, cp);
                idx++;
            }
            return;
        }
        rt_iter it = rt_val_iter(init);
        rt_val item;
        int64_t idx = 0;
        int64_t cap = (elem->size > 0 && dst_size >= 0) ? (dst_size / elem->size) : 0;
        while (rt_iter_next(&it, &item)) {
            if (idx >= cap) rt_fail("IndexError", "too many initializers for array");
            cffi_write_c_value(elem, dst + idx * elem->size, item, keep_owner);
            idx++;
        }
        return;
    }
    if (ct->kind == CFFI_K_STRUCT || ct->kind == CFFI_K_UNION) {
        if (rt_val_is_dict(init)) {
            rt_dict *d = rt_val_dict_ptr(init);
            for (int64_t i = 0; i < ct->nfields; i++) {
                cffi_cfield *f = ct->fields[i];
                rt_val fv;
                if (f->name && rt_dict_lookup(d, sys_cstr(f->name), &fv)) cffi_write_c_value(f->type, dst + f->offset, fv, keep_owner);
            }
            return;
        }
        if (rt_val_is_list(init) || rt_val_is_tuple(init)) {
            rt_iter it = rt_val_iter(init);
            rt_val item;
            int64_t idx = 0;
            while (rt_iter_next(&it, &item)) {
                if (idx >= ct->nfields) rt_fail("ValueError", "too many initializers for struct/union");
                cffi_write_c_value(ct->fields[idx]->type, dst + ct->fields[idx]->offset, item, keep_owner);
                idx++;
            }
            return;
        }
    }
    cffi_write_c_value(ct, dst, init, keep_owner);
}

static bool cffi_buf_hook_impl(rt_val v, unsigned char **p, int64_t *len, int *ro)
{
    if (cffi_is_buffer(v)) {
        cffi_buffer_obj *b = (cffi_buffer_obj *)rt_val_obj_ptr(v);
        *p = b->data;
        *len = b->size;
        *ro = 0;
        return true;
    }
    if (cffi_prev_buf_hook) return cffi_prev_buf_hook(v, p, len, ro);
    return false;
}

/* ---------- libffi calls and closures ---------- */

typedef struct cffi_arg_slot {
    union {
        int64_t i64;
        int i32;
        double f64;
        void *ptr;
        unsigned char bytes[64];
    } u;
} cffi_arg_slot;

static int cffi_is_small_int_ct(const cffi_ctype *ct)
{
    if (ct->kind != CFFI_K_PRIMITIVE && ct->kind != CFFI_K_ENUM) return 0;
    if (ct->is_float) return 0;
    return ct->size > 0 && (size_t)ct->size < sizeof(ffi_arg);
}

static rt_val cffi_ffi_ret_to_py(cffi_ctype *ret_ct, const unsigned char *ret_buf)
{
    if (ret_ct->kind == CFFI_K_VOID) return rt_val_none();
    if (cffi_is_small_int_ct(ret_ct)) {
        unsigned char unpacked[16];
        memset(unpacked, 0, sizeof unpacked);
        if (ret_ct->is_signed) {
            ffi_sarg sv = 0;
            memcpy(&sv, ret_buf, sizeof sv);
            cffi_write_int_bytes(unpacked, ret_ct->size, (uint64_t)(int64_t)sv);
        } else {
            ffi_arg uv = 0;
            memcpy(&uv, ret_buf, sizeof uv);
            cffi_write_int_bytes(unpacked, ret_ct->size, (uint64_t)uv);
        }
        return cffi_read_c_value(ret_ct, unpacked, rt_val_none());
    }
    if (ret_ct->kind == CFFI_K_STRUCT || ret_ct->kind == CFFI_K_UNION) {
        cffi_cdata *cd = cffi_cdata_new(ret_ct, NULL, ret_ct->size, 1, rt_val_none());
        if (ret_ct->size > 0) memcpy(cd->data, ret_buf, (size_t)ret_ct->size);
        return cffi_cdata_val(cd);
    }
    return cffi_read_c_value(ret_ct, ret_buf, rt_val_none());
}

static void cffi_ffi_py_to_ret(cffi_ctype *ret_ct, rt_val py_ret, void *ret_buf)
{
    unsigned char tmp[64];
    if (ret_ct->kind == CFFI_K_VOID) return;
    memset(tmp, 0, sizeof tmp);
    if (ret_ct->size > (int64_t)sizeof tmp) {
        cffi_write_c_value(ret_ct, (unsigned char *)ret_buf, py_ret, rt_val_none());
        return;
    }
    cffi_write_c_value(ret_ct, tmp, py_ret, rt_val_none());
    if (cffi_is_small_int_ct(ret_ct)) {
        rt_val pv = cffi_read_c_value(ret_ct, tmp, rt_val_none());
        if (ret_ct->is_signed) { ffi_sarg sv = (ffi_sarg)cffi_to_i64(pv); memcpy(ret_buf, &sv, sizeof sv); }
        else { ffi_arg uv = (ffi_arg)cffi_to_u64(pv); memcpy(ret_buf, &uv, sizeof uv); }
        return;
    }
    if (ret_ct->size > 0) memcpy(ret_buf, tmp, (size_t)ret_ct->size);
}

static void cffi_prepare_call_arg(rt_val arg, cffi_ctype *expected, ffi_type **ft_out, void **vp_out, cffi_arg_slot *slot)
{
    const unsigned char *bp = NULL;
    int64_t bn = 0;
    memset(slot, 0, sizeof *slot);
    if (expected) {
        *ft_out = cffi_ffi_type_for(expected);
        if (cffi_is_pointer_like(expected)) {
            if ((rt_val_is_list(arg) || rt_val_is_tuple(arg)) && expected->kind == CFFI_K_POINTER && expected->item && expected->item->size > 0) {
                rt_val col = rt_iter_collect(rt_val_iter(arg));
                rt_list *lst = rt_val_list_ptr(col);
                int64_t total = lst->len * expected->item->size;
                unsigned char *buf = (unsigned char *)rt_alloc(total > 0 ? (size_t)total : 1u);
                for (int64_t i = 0; i < lst->len; i++) {
                    cffi_write_c_value(expected->item, buf + i * expected->item->size, rt_list_item(lst, i), rt_val_none());
                }
                slot->u.ptr = buf;
            } else {
                slot->u.ptr = cffi_extract_ptr(arg, expected, rt_val_none());
            }
            *vp_out = &slot->u.ptr;
            return;
        }
        if (expected->kind == CFFI_K_STRUCT || expected->kind == CFFI_K_UNION) {
            if (cffi_is_cdata(arg)) {
                *vp_out = ((cffi_cdata *)rt_val_obj_ptr(arg))->data;
                return;
            }
            unsigned char *buf = (expected->size <= (int64_t)sizeof slot->u.bytes) ? slot->u.bytes : (unsigned char *)rt_alloc((size_t)expected->size);
            memset(buf, 0, (size_t)expected->size);
            cffi_init_buffer(expected, buf, expected->size, arg, rt_val_none());
            *vp_out = buf;
            return;
        }
        cffi_write_c_value(expected, slot->u.bytes, arg, rt_val_none());
        *vp_out = slot->u.bytes;
        return;
    }
    /* variadic extra argument: C default promotions */
    if (cffi_is_cdata(arg)) {
        cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(arg);
        if (cffi_is_pointer_like(cd->ct)) {
            slot->u.ptr = cd->data;
            *ft_out = &ffi_type_pointer;
            *vp_out = &slot->u.ptr;
            return;
        }
        if (cd->ct->kind == CFFI_K_PRIMITIVE && !cd->ct->is_float && cd->ct->size < (int64_t)sizeof(int)) {
            slot->u.i32 = (int)cffi_to_i64(cffi_read_c_value(cd->ct, cd->data, rt_val_none()));
            *ft_out = &ffi_type_sint;
            *vp_out = &slot->u.i32;
            return;
        }
        if (cd->ct->kind == CFFI_K_PRIMITIVE && cd->ct->prim_id == CFFI_PRIM_FLOAT) {
            float f; memcpy(&f, cd->data, sizeof f);
            slot->u.f64 = (double)f;
            *ft_out = &ffi_type_double;
            *vp_out = &slot->u.f64;
            return;
        }
        *ft_out = cffi_ffi_type_for(cd->ct);
        *vp_out = cd->data;
        return;
    }
    if (rt_val_is_none(arg)) {
        slot->u.ptr = NULL;
        *ft_out = &ffi_type_pointer;
        *vp_out = &slot->u.ptr;
        return;
    }
    if (rt_val_is_int(arg) || rt_val_is_bool(arg)) {
        slot->u.i32 = (int)cffi_to_i64(arg);
        *ft_out = &ffi_type_sint;
        *vp_out = &slot->u.i32;
        return;
    }
    if (rt_val_is_float(arg)) {
        slot->u.f64 = cffi_to_double(arg);
        *ft_out = &ffi_type_double;
        *vp_out = &slot->u.f64;
        return;
    }
    if ((rt_val_is_bytes(arg) || rt_val_is_bytearray(arg)) && by_flat(arg, &bp, &bn)) {
        char *nb = (char *)rt_alloc((size_t)bn + 1u);
        if (bn > 0) memcpy(nb, bp, (size_t)bn);
        slot->u.ptr = nb;
        *ft_out = &ffi_type_pointer;
        *vp_out = &slot->u.ptr;
        return;
    }
    rt_fail_fmt("TypeError", "cannot pass '%s' as variadic C argument", tag_name(arg));
}

static rt_val cffi_call_func_ptr(cffi_ctype *fn_ct, void *addr, rt_val *args, int64_t nargs)
{
    ffi_type *arg_ffis_stack[16];
    void *arg_ptrs_stack[16];
    cffi_arg_slot slots_stack[16];
    if (fn_ct->kind == CFFI_K_POINTER && fn_ct->item && fn_ct->item->kind == CFFI_K_FUNCTION) fn_ct = fn_ct->item;
    if (fn_ct->kind != CFFI_K_FUNCTION) rt_fail_fmt("TypeError", "'%s' is not callable", fn_ct->cname);
    if (!addr) rt_fail("RuntimeError", "cannot call a NULL function pointer");
    if (fn_ct->has_varargs ? nargs < fn_ct->nargs : nargs != fn_ct->nargs) {
        rt_fail_fmt("TypeError", "function takes %s%lld arguments (%lld given)", fn_ct->has_varargs ? "at least " : "exactly ",
                    (long long)fn_ct->nargs, (long long)nargs);
    }
    ffi_type **arg_ffis = (nargs <= 16) ? arg_ffis_stack : (ffi_type **)rt_alloc((size_t)nargs * sizeof(ffi_type *));
    void **arg_ptrs = (nargs <= 16) ? arg_ptrs_stack : (void **)rt_alloc((size_t)nargs * sizeof(void *));
    cffi_arg_slot *slots = (nargs <= 16) ? slots_stack : (cffi_arg_slot *)rt_alloc((size_t)nargs * sizeof(cffi_arg_slot));
    for (int64_t i = 0; i < nargs; i++) {
        cffi_prepare_call_arg(args[i], (i < fn_ct->nargs) ? fn_ct->args[i] : NULL, &arg_ffis[i], &arg_ptrs[i], &slots[i]);
    }
    cffi_ctype *ret_ct = fn_ct->result ? fn_ct->result : cffi_make_void();
    ffi_type *ret_ffi = cffi_ffi_type_for(ret_ct);
    int64_t ret_sz = (int64_t)sizeof(ffi_arg);
    if (ret_ct->size > ret_sz) ret_sz = ret_ct->size;
    ffi_cif cif;
    ffi_status st;
    if (fn_ct->has_varargs) st = ffi_prep_cif_var(&cif, FFI_DEFAULT_ABI, (unsigned)fn_ct->nargs, (unsigned)nargs, ret_ffi, arg_ffis);
    else st = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, (unsigned)nargs, ret_ffi, arg_ffis);
    if (st != FFI_OK) rt_fail("RuntimeError", "ffi_prep_cif failed");
    union { ffi_arg a; long double ld; unsigned char b[64]; } ret_stack;
    unsigned char *ret_buf = (ret_sz <= (int64_t)sizeof ret_stack) ? ret_stack.b : (unsigned char *)rt_alloc((size_t)ret_sz);
    memset(ret_buf, 0, (size_t)ret_sz);
    void (*fn_ptr)(void) = NULL;
    memcpy(&fn_ptr, &addr, sizeof fn_ptr);
    rt_gc_detach_guard dg;
    errno = cffi_errno_val;
    rt_gc_detach_enter(&dg);
    ffi_call(&cif, fn_ptr, ret_buf, arg_ptrs);
    int saved_err = errno;
    rt_gc_detach_leave(&dg);
    cffi_errno_val = saved_err;
    return cffi_ffi_ret_to_py(ret_ct, ret_buf);
}

static void cffi_closure_trampoline(ffi_cif *cif, void *ret, void **args, void *userdata)
{
    cffi_closure_rec *rec = (cffi_closure_rec *)userdata;
    cffi_ctype *fn_ct = rec->fn_ct;
    int64_t nargs = fn_ct->nargs;
    rt_val py_args_stack[16];
    rt_val *py_args = (nargs <= 16) ? py_args_stack : (rt_val *)rt_alloc((size_t)nargs * sizeof(rt_val));
    (void)cif;
    for (int64_t i = 0; i < nargs; i++) {
        py_args[i] = cffi_read_c_value(fn_ct->args[i], (const unsigned char *)args[i], rt_val_none());
    }
    cffi_errno_val = errno;
    rt_val py_ret = rt_val_call(rec->callable, py_args, nargs);
    cffi_ffi_py_to_ret(fn_ct->result, py_ret, ret);
    errno = cffi_errno_val;
}

/* ---------- CData slots ---------- */

static rt_val cffi_cdata_repr(rt_val *a, int64_t n)
{
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    char buf[320];
    (void)n;
    if (cd->ct->kind == CFFI_K_PRIMITIVE || cd->ct->kind == CFFI_K_ENUM) {
        rt_str rs = rt_val_repr(cffi_read_c_value(cd->ct, cd->data, rt_val_none()));
        const char *ename = NULL;
        if (cd->ct->kind == CFFI_K_ENUM) {
            rt_val cur = cffi_read_c_value(cd->ct, cd->data, rt_val_none());
            if (rt_val_is_int(cur) || rt_val_is_bool(cur)) {
                for (int64_t ei = 0; ei < cd->ct->nenums; ei++) {
                    if (cd->ct->enum_vals[ei] == cffi_to_i64(cur)) { ename = cd->ct->enum_names[ei]; break; }
                }
            }
        }
        if (ename != NULL) {
            snprintf(buf, sizeof buf, "<cdata '%s' %.*s: %s>", cd->ct->cname, (int)(rs.len > 200 ? 200 : rs.len), rs.p, ename);
        } else {
            snprintf(buf, sizeof buf, "<cdata '%s' %.*s>", cd->ct->cname, (int)(rs.len > 200 ? 200 : rs.len), rs.p);
        }
    } else if (cd->is_own) {
        snprintf(buf, sizeof buf, "<cdata '%s' owning %lld bytes>", cd->ct->cname, (long long)cd->own_size);
    } else if (cd->data == NULL && cffi_is_pointer_like(cd->ct)) {
        snprintf(buf, sizeof buf, "<cdata '%s' NULL>", cd->ct->cname);
    } else {
        snprintf(buf, sizeof buf, "<cdata '%s' 0x%llx>", cd->ct->cname, (unsigned long long)(uintptr_t)cd->data);
    }
    return sys_cstr(buf);
}

static cffi_cfield *cffi_find_field(cffi_ctype *ct, const char *name)
{
    if (ct->kind == CFFI_K_POINTER && ct->item && (ct->item->kind == CFFI_K_STRUCT || ct->item->kind == CFFI_K_UNION)) ct = ct->item;
    if (ct->kind != CFFI_K_STRUCT && ct->kind != CFFI_K_UNION) return NULL;
    for (int64_t i = 0; i < ct->nfields; i++) {
        if (ct->fields[i]->name && strcmp(ct->fields[i]->name, name) == 0) return ct->fields[i];
    }
    return NULL;
}

static rt_val cffi_cdata_getattr(rt_val *a, int64_t n)
{
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    if (n != 2) rt_fail("TypeError", "__getattr__ expects 1 argument");
    const char *name = cffi_str_cstr(a[1], "attribute name");
    cffi_cfield *f = cffi_find_field(cd->ct, name);
    if (!f) rt_fail_fmt("AttributeError", "cdata '%s' has no field '%s'", cd->ct->cname, name);
    if (!cd->data) rt_fail("RuntimeError", "cannot read fields from a NULL pointer");
    return cffi_read_c_value(f->type, cd->data + f->offset, a[0]);
}

static rt_val cffi_cdata_setattr(rt_val *a, int64_t n)
{
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    if (n != 3) rt_fail("TypeError", "__setattr__ expects 2 arguments");
    const char *name = cffi_str_cstr(a[1], "attribute name");
    cffi_cfield *f = cffi_find_field(cd->ct, name);
    if (!f) rt_fail_fmt("AttributeError", "cdata '%s' has no field '%s'", cd->ct->cname, name);
    if (!cd->data) rt_fail("RuntimeError", "cannot write fields to a NULL pointer");
    cffi_write_c_value(f->type, cd->data + f->offset, a[2], a[0]);
    return rt_val_none();
}

static int64_t cffi_norm_index(int64_t idx, const cffi_cdata *cd)
{
    if (cd->ct->kind == CFFI_K_ARRAY && cd->arr_len >= 0 && (idx < 0 || idx >= cd->arr_len)) rt_fail("IndexError", "cdata index out of range");
    return idx;
}

static rt_val cffi_cdata_getitem(rt_val *a, int64_t n)
{
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    (void)n;
    if (cd->ct->kind != CFFI_K_POINTER && cd->ct->kind != CFFI_K_ARRAY) rt_fail_fmt("TypeError", "cdata '%s' cannot be indexed", cd->ct->cname);
    cffi_ctype *elem = cd->ct->item;
    if (!elem || elem->size < 0) rt_fail_fmt("TypeError", "cannot index pointer to '%s'", elem ? elem->cname : "void");
    if (!cd->data) rt_fail("RuntimeError", "cannot dereference a NULL pointer");
    if (rt_val_is_obj(a[1]) && rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &rt_type_slice)) {
        int64_t start = 0, stop = cd->arr_len;
        rt_val sv = rt_val_getattr_default(a[1], rt_name_c("start"), rt_val_none());
        rt_val ev = rt_val_getattr_default(a[1], rt_name_c("stop"), rt_val_none());
        if (!rt_val_is_none(sv)) start = cffi_to_i64(sv);
        if (!rt_val_is_none(ev)) stop = cffi_to_i64(ev);
        if (cd->arr_len >= 0) {
            if (start < 0) start += cd->arr_len;
            if (stop < 0) stop += cd->arr_len;
            if (start < 0) start = 0;
            if (stop > cd->arr_len) stop = cd->arr_len;
        }
        int64_t count = (stop > start) ? (stop - start) : 0;
        return cffi_cdata_val(cffi_cdata_new(cffi_make_arr(elem, count), cd->data + start * elem->size, count * elem->size, 0, a[0]));
    }
    int64_t idx = cffi_norm_index(cffi_to_i64(a[1]), cd);
    return cffi_read_c_value(elem, cd->data + idx * elem->size, a[0]);
}

static rt_val cffi_cdata_setitem(rt_val *a, int64_t n)
{
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    (void)n;
    if (cd->ct->kind != CFFI_K_POINTER && cd->ct->kind != CFFI_K_ARRAY) rt_fail_fmt("TypeError", "cdata '%s' does not support item assignment", cd->ct->cname);
    cffi_ctype *elem = cd->ct->item;
    if (!elem || elem->size < 0) rt_fail("TypeError", "cannot index incomplete type");
    if (!cd->data) rt_fail("RuntimeError", "cannot dereference a NULL pointer");
    int64_t idx = cffi_norm_index(cffi_to_i64(a[1]), cd);
    cffi_write_c_value(elem, cd->data + idx * elem->size, a[2], a[0]);
    return rt_val_none();
}

static rt_val cffi_cdata_len(rt_val *a, int64_t n)
{
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    (void)n;
    if (cd->ct->kind != CFFI_K_ARRAY || cd->arr_len < 0) rt_fail_fmt("TypeError", "cdata '%s' has no len()", cd->ct->cname);
    return rt_val_int(cd->arr_len);
}

static rt_val cffi_cdata_bool(rt_val *a, int64_t n)
{
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    (void)n;
    if (cffi_is_pointer_like(cd->ct)) return rt_val_bool(cd->data != NULL);
    if (cd->ct->kind == CFFI_K_PRIMITIVE || cd->ct->kind == CFFI_K_ENUM) {
        rt_val pv = cffi_read_c_value(cd->ct, cd->data, rt_val_none());
        if (rt_val_is_bytes(pv)) return rt_val_bool(rt_val_bytes_ptr(pv)->len > 0 && cd->data[0] != 0);
        return rt_val_bool(rt_val_truthy(pv));
    }
    return rt_val_bool(1);
}

static rt_val cffi_cdata_int(rt_val *a, int64_t n)
{
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    (void)n;
    if (cffi_is_pointer_like(cd->ct)) return cffi_u64_to_val((uint64_t)(uintptr_t)cd->data);
    if (cd->ct->kind == CFFI_K_PRIMITIVE || cd->ct->kind == CFFI_K_ENUM) {
        rt_val pv = cffi_read_c_value(cd->ct, cd->data, rt_val_none());
        if (rt_val_is_bytes(pv)) return rt_val_int((rt_int)cd->data[0]);
        if (rt_val_is_str(pv)) return rt_val_int((rt_int)cffi_first_cp(pv));
        if (rt_val_is_float(pv)) return rt_val_int((rt_int)rt_val_flt(pv));
        return pv;
    }
    rt_fail_fmt("TypeError", "int() not supported on cdata '%s'", cd->ct->cname);
}

static rt_val cffi_cdata_float(rt_val *a, int64_t n)
{
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    (void)n;
    if (cd->ct->kind == CFFI_K_PRIMITIVE || cd->ct->kind == CFFI_K_ENUM) {
        rt_val pv = cffi_read_c_value(cd->ct, cd->data, rt_val_none());
        if (rt_val_is_bytes(pv)) return rt_val_float((rt_float)cd->data[0]);
        return rt_val_float((rt_float)cffi_to_double(pv));
    }
    rt_fail_fmt("TypeError", "float() not supported on cdata '%s'", cd->ct->cname);
}

static rt_val cffi_cdata_add(rt_val *a, int64_t n)
{
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    (void)n;
    if (cd->ct->kind != CFFI_K_POINTER && cd->ct->kind != CFFI_K_ARRAY) return rt_not_implemented();
    if (!rt_val_is_int(a[1]) && !rt_val_is_bool(a[1]) && !rt_val_is_big(a[1])) return rt_not_implemented();
    cffi_ctype *elem = cd->ct->item;
    if (!elem || elem->size <= 0) rt_fail("TypeError", "cannot do pointer arithmetic on incomplete type");
    cffi_ctype *pct = (cd->ct->kind == CFFI_K_POINTER) ? cd->ct : cffi_make_ptr(elem);
    return cffi_cdata_val(cffi_cdata_new(pct, cd->data + cffi_to_i64(a[1]) * elem->size, 0, 0, a[0]));
}

static rt_val cffi_cdata_sub(rt_val *a, int64_t n)
{
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    (void)n;
    if (cd->ct->kind != CFFI_K_POINTER && cd->ct->kind != CFFI_K_ARRAY) return rt_not_implemented();
    cffi_ctype *elem = cd->ct->item;
    if (!elem || elem->size <= 0) rt_fail("TypeError", "cannot do pointer arithmetic on incomplete type");
    if (cffi_is_cdata(a[1])) {
        cffi_cdata *other = (cffi_cdata *)rt_val_obj_ptr(a[1]);
        return rt_val_int((rt_int)((cd->data - other->data) / (ptrdiff_t)elem->size));
    }
    if (rt_val_is_int(a[1]) || rt_val_is_bool(a[1])) {
        cffi_ctype *pct = (cd->ct->kind == CFFI_K_POINTER) ? cd->ct : cffi_make_ptr(elem);
        return cffi_cdata_val(cffi_cdata_new(pct, cd->data - cffi_to_i64(a[1]) * elem->size, 0, 0, a[0]));
    }
    return rt_not_implemented();
}

static rt_val cffi_cdata_eq(rt_val *a, int64_t n)
{
    (void)n;
    if (!cffi_is_cdata(a[1])) return rt_val_bool(0);
    return rt_val_bool(((cffi_cdata *)rt_val_obj_ptr(a[0]))->data == ((cffi_cdata *)rt_val_obj_ptr(a[1]))->data);
}

static rt_val cffi_cdata_ne(rt_val *a, int64_t n)
{
    return rt_val_bool(!rt_val_bval(cffi_cdata_eq(a, n)));
}

static rt_val cffi_cdata_hash(rt_val *a, int64_t n)
{
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    uintptr_t h = (uintptr_t)cd->data;
    (void)n;
    if (h == 0) h = (uintptr_t)cd;
    return rt_val_int((rt_int)(h & 0x7FFFFFFFFFFFull));
}

static rt_val cffi_cdata_call(rt_val *a, int64_t n)
{
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    rt_tuple *pos = (n > 1 && rt_val_is_tuple(a[1])) ? rt_val_tuple_ptr(a[1]) : NULL;
    return cffi_call_func_ptr(cd->ct, (void *)cd->data, pos ? pos->items : NULL, pos ? pos->len : 0);
}

static rt_val cffi_cdata_iter_fn(rt_val *a, int64_t n)
{
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    (void)n;
    if (cd->ct->kind != CFFI_K_ARRAY || cd->arr_len < 0) rt_fail_fmt("TypeError", "cdata '%s' does not support iteration", cd->ct->cname);
    rt_list *lst = rt_list_new();
    for (int64_t i = 0; i < cd->arr_len; i++) {
        rt_list_append(lst, cffi_read_c_value(cd->ct->item, cd->data + i * cd->ct->item->size, a[0]));
    }
    rt_val lv = rt_val_list(lst);
    return rt_val_call(rt_val_getattr(lv, rt_name_c("__iter__")), NULL, 0);
}

/* ---------- CType & CField property getters ---------- */

static rt_val cffi_ctype_repr(rt_val *a, int64_t n)
{
    char buf[320];
    (void)n;
    snprintf(buf, sizeof buf, "<ctype '%s'>", ((cffi_ctype *)rt_val_obj_ptr(a[0]))->cname);
    return sys_cstr(buf);
}

static rt_val cffi_ctype_kind(rt_val *a, int64_t n)
{
    (void)n;
    switch (((cffi_ctype *)rt_val_obj_ptr(a[0]))->kind) {
    case CFFI_K_VOID:      return sys_cstr("void");
    case CFFI_K_PRIMITIVE: return sys_cstr("primitive");
    case CFFI_K_POINTER:   return sys_cstr("pointer");
    case CFFI_K_ARRAY:     return sys_cstr("array");
    case CFFI_K_STRUCT:    return sys_cstr("struct");
    case CFFI_K_UNION:     return sys_cstr("union");
    case CFFI_K_ENUM:      return sys_cstr("enum");
    case CFFI_K_FUNCTION:  return sys_cstr("function");
    }
    return sys_cstr("void");
}

static rt_val cffi_ctype_cname(rt_val *a, int64_t n) { (void)n; return sys_cstr(((cffi_ctype *)rt_val_obj_ptr(a[0]))->cname); }

static rt_val cffi_ctype_item(rt_val *a, int64_t n)
{
    cffi_ctype *ct = (cffi_ctype *)rt_val_obj_ptr(a[0]);
    (void)n;
    return ct->item ? rt_val_obj(&ct->item->hdr) : rt_val_none();
}

static rt_val cffi_ctype_length(rt_val *a, int64_t n)
{
    cffi_ctype *ct = (cffi_ctype *)rt_val_obj_ptr(a[0]);
    (void)n;
    return (ct->kind == CFFI_K_ARRAY && ct->length >= 0) ? rt_val_int(ct->length) : rt_val_none();
}

static rt_val cffi_ctype_fields(rt_val *a, int64_t n)
{
    cffi_ctype *ct = (cffi_ctype *)rt_val_obj_ptr(a[0]);
    (void)n;
    if ((ct->kind != CFFI_K_STRUCT && ct->kind != CFFI_K_UNION) || !ct->is_complete) return rt_val_none();
    int mt = rt_mt_is_active();
    if (mt) rt_lock_acquire(&cffi_lock);
    rt_tuple *cached = rt_val_is_tuple(ct->fields_cache) ? rt_val_tuple_ptr(ct->fields_cache) : NULL;
    if (!cached) {
        if (mt) rt_lock_release(&cffi_lock);
        rt_tuple *built = rt_tuple_new(ct->nfields);
        for (int64_t i = 0; i < ct->nfields; i++) {
            rt_val pair[2] = { sys_cstr(ct->fields[i]->name ? ct->fields[i]->name : ""), rt_val_obj(&ct->fields[i]->hdr) };
            built->items[i] = rt_val_tuple(rt_tuple_from(2, pair));
        }
        if (mt) rt_lock_acquire(&cffi_lock);
        if (rt_val_is_tuple(ct->fields_cache)) {
            cached = rt_val_tuple_ptr(ct->fields_cache);
        } else {
            ct->fields_cache = rt_val_tuple(built);
            rt_gc_wb_val(&ct->fields_cache, ct->fields_cache);
            cached = built;
        }
    }
    if (mt) rt_lock_release(&cffi_lock);
    rt_list *lst = rt_list_new_cap(cached->len);
    for (int64_t i = 0; i < cached->len; i++) rt_list_append(lst, cached->items[i]);
    return rt_val_list(lst);
}

static cffi_ctype *cffi_fn_of(cffi_ctype *ct)
{
    if (ct->kind == CFFI_K_POINTER && ct->item && ct->item->kind == CFFI_K_FUNCTION) return ct->item;
    return ct;
}

static rt_val cffi_ctype_args(rt_val *a, int64_t n)
{
    cffi_ctype *ct = cffi_fn_of((cffi_ctype *)rt_val_obj_ptr(a[0]));
    (void)n;
    if (ct->kind != CFFI_K_FUNCTION) return rt_val_none();
    rt_tuple *tup = rt_tuple_new(ct->nargs);
    for (int64_t i = 0; i < ct->nargs; i++) tup->items[i] = rt_val_obj(&ct->args[i]->hdr);
    return rt_val_tuple(tup);
}

static rt_val cffi_ctype_result(rt_val *a, int64_t n)
{
    cffi_ctype *ct = cffi_fn_of((cffi_ctype *)rt_val_obj_ptr(a[0]));
    (void)n;
    if (ct->kind != CFFI_K_FUNCTION || !ct->result) return rt_val_none();
    return rt_val_obj(&ct->result->hdr);
}

static rt_val cffi_ctype_ellipsis(rt_val *a, int64_t n)
{
    (void)n;
    return rt_val_bool(cffi_fn_of((cffi_ctype *)rt_val_obj_ptr(a[0]))->has_varargs != 0);
}

static rt_val cffi_ctype_abi(rt_val *a, int64_t n) { (void)n; return rt_val_int(((cffi_ctype *)rt_val_obj_ptr(a[0]))->abi); }

static rt_val cffi_ctype_elements(rt_val *a, int64_t n)
{
    cffi_ctype *ct = (cffi_ctype *)rt_val_obj_ptr(a[0]);
    rt_dict *d = rt_dict_new();
    (void)n;
    for (int64_t i = 0; i < ct->nenums; i++) rt_dict_set(d, rt_val_int((rt_int)ct->enum_vals[i]), sys_cstr(ct->enum_names[i]));
    return rt_val_dict(d);
}

static rt_val cffi_ctype_relements(rt_val *a, int64_t n)
{
    cffi_ctype *ct = (cffi_ctype *)rt_val_obj_ptr(a[0]);
    rt_dict *d = rt_dict_new();
    (void)n;
    for (int64_t i = 0; i < ct->nenums; i++) rt_dict_set(d, sys_cstr(ct->enum_names[i]), rt_val_int((rt_int)ct->enum_vals[i]));
    return rt_val_dict(d);
}

static rt_val cffi_cfield_type(rt_val *a, int64_t n) { (void)n; return rt_val_obj(&((cffi_cfield *)rt_val_obj_ptr(a[0]))->type->hdr); }
static rt_val cffi_cfield_offset(rt_val *a, int64_t n) { (void)n; return rt_val_int((rt_int)((cffi_cfield *)rt_val_obj_ptr(a[0]))->offset); }
static rt_val cffi_cfield_bitshift(rt_val *a, int64_t n) { (void)n; return rt_val_int(((cffi_cfield *)rt_val_obj_ptr(a[0]))->bitshift); }
static rt_val cffi_cfield_bitsize(rt_val *a, int64_t n) { (void)n; return rt_val_int(((cffi_cfield *)rt_val_obj_ptr(a[0]))->bitsize); }

/* ---------- Buffer object ---------- */

static rt_val cffi_buf_new(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3 || !cffi_is_cdata(a[1])) rt_fail("TypeError", "buffer() requires (cdata[, size])");
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[1]);
    int64_t sz = (n == 3 && !rt_val_is_none(a[2])) ? cffi_to_i64(a[2]) : -1;
    if (sz < 0) {
        if (cd->is_own && cd->own_size >= 0) sz = cd->own_size;
        else if (cd->ct->kind == CFFI_K_POINTER && cd->ct->item && cd->ct->item->size >= 0) sz = cd->ct->item->size;
        else if (cd->ct->size >= 0) sz = cd->ct->size;
        else rt_fail("TypeError", "cannot determine buffer size");
    }
    cffi_buffer_obj *b = (cffi_buffer_obj *)rt_obj_new(&cffi_buffer_class, sizeof(cffi_buffer_obj));
    b->data = cd->data;
    b->size = sz;
    b->keepalive = a[1];
    return rt_val_obj(&b->hdr);
}

static rt_val cffi_buf_len(rt_val *a, int64_t n) { (void)n; return rt_val_int((rt_int)((cffi_buffer_obj *)rt_val_obj_ptr(a[0]))->size); }

static void cffi_slice_bounds(rt_val sl, int64_t size, int64_t *start, int64_t *stop)
{
    rt_val sv = rt_val_getattr_default(sl, rt_name_c("start"), rt_val_none());
    rt_val ev = rt_val_getattr_default(sl, rt_name_c("stop"), rt_val_none());
    *start = 0;
    *stop = size;
    if (!rt_val_is_none(sv)) *start = cffi_to_i64(sv);
    if (!rt_val_is_none(ev)) *stop = cffi_to_i64(ev);
    if (*start < 0) *start += size;
    if (*stop < 0) *stop += size;
    if (*start < 0) *start = 0;
    if (*stop > size) *stop = size;
}

static rt_val cffi_buf_getitem(rt_val *a, int64_t n)
{
    cffi_buffer_obj *b = (cffi_buffer_obj *)rt_val_obj_ptr(a[0]);
    (void)n;
    if (rt_val_is_obj(a[1]) && rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &rt_type_slice)) {
        int64_t start, stop;
        cffi_slice_bounds(a[1], b->size, &start, &stop);
        return rt_bytes_from(b->data + start, (stop > start) ? (stop - start) : 0);
    }
    int64_t idx = cffi_to_i64(a[1]);
    if (idx < 0) idx += b->size;
    if (idx < 0 || idx >= b->size) rt_fail("IndexError", "buffer index out of range");
    return rt_bytes_from(b->data + idx, 1);
}

static rt_val cffi_buf_setitem(rt_val *a, int64_t n)
{
    cffi_buffer_obj *b = (cffi_buffer_obj *)rt_val_obj_ptr(a[0]);
    const unsigned char *sp = NULL;
    int64_t slen = 0;
    (void)n;
    if (rt_val_is_obj(a[1]) && rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &rt_type_slice)) {
        int64_t start, stop;
        cffi_slice_bounds(a[1], b->size, &start, &stop);
        if (!by_flat(a[2], &sp, &slen)) rt_fail("TypeError", "buffer slice assignment requires a bytes-like object");
        if (slen != ((stop > start) ? (stop - start) : 0)) rt_fail("ValueError", "cannot modify size of memory buffer");
        if (slen > 0) memcpy(b->data + start, sp, (size_t)slen);
        return rt_val_none();
    }
    int64_t idx = cffi_to_i64(a[1]);
    if (idx < 0) idx += b->size;
    if (idx < 0 || idx >= b->size) rt_fail("IndexError", "buffer index out of range");
    if (by_flat(a[2], &sp, &slen) && slen == 1) b->data[idx] = sp[0];
    else b->data[idx] = (unsigned char)cffi_to_i64(a[2]);
    return rt_val_none();
}

/* ---------- CLibrary (ABI mode dlopen) ---------- */

static rt_val cffi_clib_load_function(rt_val *a, int64_t n)
{
    cffi_clib_obj *lib = (cffi_clib_obj *)rt_val_obj_ptr(a[0]);
    if (n != 3 || !cffi_is_ctype(a[1])) rt_fail("TypeError", "load_function(ctype, name)");
    const char *name = cffi_str_cstr(a[2], "symbol name");
    if (lib->closed) rt_fail("ValueError", "library already closed");
    void *sym = dlsym(lib->handle, name);
    if (!sym) {
        const char *err = dlerror();
        rt_fail_fmt("AttributeError", "function/symbol '%s' not found in library '%s': %s", name, lib->path ? lib->path : "<None>", err ? err : "not found");
    }
    return cffi_cdata_val(cffi_cdata_new((cffi_ctype *)rt_val_obj_ptr(a[1]), (unsigned char *)sym, 0, 0, a[0]));
}

static void *cffi_clib_sym(rt_val *a, int64_t n, int need)
{
    cffi_clib_obj *lib = (cffi_clib_obj *)rt_val_obj_ptr(a[0]);
    if (n != need || !cffi_is_ctype(a[1])) rt_fail("TypeError", "expected (ctype, name[, value])");
    const char *name = cffi_str_cstr(a[2], "variable name");
    void *sym = dlsym(lib->handle, name);
    if (!sym) rt_fail_fmt("AttributeError", "variable '%s' not found", name);
    return sym;
}

static rt_val cffi_clib_read_variable(rt_val *a, int64_t n)
{
    void *sym = cffi_clib_sym(a, n, 3);
    return cffi_read_c_value((cffi_ctype *)rt_val_obj_ptr(a[1]), (const unsigned char *)sym, a[0]);
}

static rt_val cffi_clib_write_variable(rt_val *a, int64_t n)
{
    void *sym = cffi_clib_sym(a, n, 4);
    cffi_write_c_value((cffi_ctype *)rt_val_obj_ptr(a[1]), (unsigned char *)sym, a[3], a[0]);
    return rt_val_none();
}

static rt_val cffi_clib_close(rt_val *a, int64_t n)
{
    cffi_clib_obj *lib = (cffi_clib_obj *)rt_val_obj_ptr(a[0]);
    (void)n;
    if (!lib->closed && lib->handle) {
        dlclose(lib->handle);
        lib->closed = 1;
    }
    return rt_val_none();
}

/* ---------- _cffi_exports[] table handed to compiled CFFI 1.0 `.so` modules ---------- */

static int cffi_exp_to_c_i8(cffi_pyobj_shim *o) { return (int)(int8_t)rt_cffi_shim_as_i64(o); }
static int cffi_exp_to_c_u8(cffi_pyobj_shim *o) { return (int)(uint8_t)rt_cffi_shim_as_u64(o); }
static int cffi_exp_to_c_i16(cffi_pyobj_shim *o) { return (int)(int16_t)rt_cffi_shim_as_i64(o); }
static int cffi_exp_to_c_u16(cffi_pyobj_shim *o) { return (int)(uint16_t)rt_cffi_shim_as_u64(o); }
static int cffi_exp_to_c_i32(cffi_pyobj_shim *o) { return (int)(int32_t)rt_cffi_shim_as_i64(o); }
static unsigned int cffi_exp_to_c_u32(cffi_pyobj_shim *o) { return (unsigned int)(uint32_t)rt_cffi_shim_as_u64(o); }
static long long cffi_exp_to_c_i64(cffi_pyobj_shim *o) { return rt_cffi_shim_as_i64(o); }
static unsigned long long cffi_exp_to_c_u64(cffi_pyobj_shim *o) { return rt_cffi_shim_as_u64(o); }

static int cffi_exp_to_c_char(cffi_pyobj_shim *o)
{
    const unsigned char *bp = NULL;
    int64_t bn = 0;
    rt_val v = cffi_shim_unbox(o);
    if (rt_val_is_bytes(v) && by_flat(v, &bp, &bn) && bn == 1) return (int)bp[0];
    rt_cffi_shim_set_err("TypeError", "must be a bytes of length 1");
    return -1;
}

static cffi_pyobj_shim *cffi_exp_from_c_pointer(char *data, cffi_ctype *ct)
{
    return rt_cffi_shim_box(cffi_cdata_val(cffi_cdata_new(ct, (unsigned char *)data, 0, 0, rt_val_none())));
}

static char *cffi_exp_to_c_pointer(cffi_pyobj_shim *o, cffi_ctype *ct)
{
    rt_val v = cffi_shim_unbox(o);
    char buf[256];
    if (cffi_is_cdata(v)) {
        cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(v);
        if (cffi_is_pointer_like(cd->ct)) return (char *)cd->data;
    }
    if (cffi_is_bltn(v)) return (char *)((cffi_bltn_fn_obj *)rt_val_obj_ptr(v))->direct_fn;
    if (rt_val_is_none(v)) return NULL;
    snprintf(buf, sizeof buf, "initializer for ctype '%s' must be a cdata pointer, not %s", ct ? ct->cname : "void *", tag_name(v));
    rt_cffi_shim_set_err("TypeError", buf);
    return NULL;
}

static void cffi_exp_restore_errno(void) { errno = cffi_errno_val; }
static void cffi_exp_save_errno(void) { cffi_errno_val = errno; }

static cffi_pyobj_shim *cffi_exp_from_c_char(char x)
{
    unsigned char ch = (unsigned char)x;
    return rt_cffi_shim_box(rt_bytes_from(&ch, 1));
}

static cffi_pyobj_shim *cffi_exp_from_c_deref(char *data, cffi_ctype *ct)
{
    if (ct->kind == CFFI_K_STRUCT || ct->kind == CFFI_K_UNION) {
        cffi_cdata *cd = cffi_cdata_new(ct, NULL, ct->size, 1, rt_val_none());
        if (ct->size > 0) memcpy(cd->data, data, (size_t)ct->size);
        return rt_cffi_shim_box(cffi_cdata_val(cd));
    }
    return rt_cffi_shim_box(cffi_read_c_value(ct, (const unsigned char *)data, rt_val_none()));
}

static int cffi_exp_to_c(char *dst, cffi_ctype *ct, cffi_pyobj_shim *o)
{
    rt_val v = cffi_shim_unbox(o);
    char buf[256];
    if (ct->kind == CFFI_K_STRUCT || ct->kind == CFFI_K_UNION) {
        if (cffi_is_cdata(v)) {
            cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(v);
            if (cd->ct->kind == ct->kind && cd->ct->size == ct->size) {
                if (ct->size > 0) memcpy(dst, cd->data, (size_t)ct->size);
                return 0;
            }
        }
        if (rt_val_is_list(v) || rt_val_is_tuple(v) || rt_val_is_dict(v)) {
            if (ct->size > 0) memset(dst, 0, (size_t)ct->size);
            cffi_init_buffer(ct, (unsigned char *)dst, ct->size, v, rt_val_none());
            return 0;
        }
        snprintf(buf, sizeof buf, "initializer for ctype '%s' must be a cdata, list, tuple or dict, not %s", ct->cname, tag_name(v));
        rt_cffi_shim_set_err("TypeError", buf);
        return -1;
    }
    cffi_write_c_value(ct, (unsigned char *)dst, v, rt_val_none());
    return 0;
}

static cffi_pyobj_shim *cffi_exp_from_c_struct(char *data, cffi_ctype *ct)
{
    cffi_cdata *cd = cffi_cdata_new(ct, NULL, ct->size, 1, rt_val_none());
    if (ct->size > 0) memcpy(cd->data, data, (size_t)ct->size);
    return rt_cffi_shim_box(cffi_cdata_val(cd));
}

static wchar_t cffi_exp_to_c_wchar_t(cffi_pyobj_shim *o)
{
    rt_val v = cffi_shim_unbox(o);
    if (rt_val_is_str(v)) return (wchar_t)cffi_first_cp(v);
    return (wchar_t)rt_cffi_shim_as_i64(o);
}

static cffi_pyobj_shim *cffi_exp_from_c_wchar_t(wchar_t x) { return rt_cffi_shim_box(cffi_utf8_val((uint32_t)x)); }
static long double cffi_exp_to_c_long_double(cffi_pyobj_shim *o) { return (long double)rt_cffi_shim_as_double(o); }
static _Bool cffi_exp_to_c_bool(cffi_pyobj_shim *o) { return rt_val_truthy(cffi_shim_unbox(o)) ? 1 : 0; }

static ptrdiff_t cffi_exp_prepare_ptr_arg(cffi_ctype *ct, cffi_pyobj_shim *init, char **output_data)
{
    rt_val v = cffi_shim_unbox(init);
    const unsigned char *bp = NULL;
    int64_t bn = 0;
    char buf[256];
    cffi_ctype *elem = (ct && (ct->kind == CFFI_K_POINTER || ct->kind == CFFI_K_ARRAY)) ? ct->item : NULL;
    if (cffi_is_cdata(v)) {
        cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(v);
        if (cffi_is_pointer_like(cd->ct)) { *output_data = (char *)cd->data; return 0; }
    }
    if (cffi_is_bltn(v)) { *output_data = (char *)((cffi_bltn_fn_obj *)rt_val_obj_ptr(v))->direct_fn; return 0; }
    if (rt_val_is_none(v)) { *output_data = NULL; return 0; }
    if ((rt_val_is_bytes(v) || rt_val_is_bytearray(v)) && elem && (elem->is_char || elem->kind == CFFI_K_VOID || (elem->kind == CFFI_K_PRIMITIVE && elem->size == 1)) && by_flat(v, &bp, &bn)) {
        *output_data = NULL;
        return (ptrdiff_t)(bn + 1);
    }
    if ((rt_val_is_list(v) || rt_val_is_tuple(v)) && elem && elem->size > 0) {
        int64_t len = rt_val_is_list(v) ? rt_val_list_ptr(v)->len : rt_val_tuple_ptr(v)->len;
        *output_data = NULL;
        return (ptrdiff_t)((len > 0 ? len : 1) * elem->size);
    }
    snprintf(buf, sizeof buf, "initializer for ctype '%s' must be a cdata pointer, not %s", ct ? ct->cname : "void *", tag_name(v));
    rt_cffi_shim_set_err("TypeError", buf);
    return -1;
}

static int cffi_exp_convert_array_from_obj(char *dst, cffi_ctype *ct, cffi_pyobj_shim *init)
{
    rt_val v = cffi_shim_unbox(init);
    const unsigned char *bp = NULL;
    int64_t bn = 0;
    cffi_ctype *elem = (ct && (ct->kind == CFFI_K_POINTER || ct->kind == CFFI_K_ARRAY)) ? ct->item : NULL;
    if (!elem) { rt_cffi_shim_set_err("TypeError", "invalid array/pointer ctype"); return -1; }
    if ((rt_val_is_bytes(v) || rt_val_is_bytearray(v)) && by_flat(v, &bp, &bn)) {
        if (bn > 0) memcpy(dst, bp, (size_t)bn);
        dst[bn] = '\0';
        return 0;
    }
    if (rt_val_is_list(v) || rt_val_is_tuple(v)) {
        rt_iter it = rt_val_iter(v);
        rt_val item;
        int64_t idx = 0;
        while (rt_iter_next(&it, &item)) {
            cffi_write_c_value(elem, (unsigned char *)dst + idx * elem->size, item, rt_val_none());
            idx++;
        }
        return 0;
    }
    rt_cffi_shim_set_err("TypeError", "cannot convert object to C array");
    return -1;
}

static void cffi_exp_call_python(void *externpy, char *args) { (void)externpy; (void)args; }
static int cffi_exp_to_c_wchar3216(cffi_pyobj_shim *o) { return (int)cffi_exp_to_c_wchar_t(o); }
static cffi_pyobj_shim *cffi_exp_from_c_wchar3216(int x) { return cffi_exp_from_c_wchar_t((wchar_t)x); }

#define CFFI_SET_EXPORT(arr, idx, fn) do { void *tmp_p_ = NULL; memcpy(&tmp_p_, &(fn), sizeof tmp_p_); (arr)[(idx)] = tmp_p_; } while (0)

static void cffi_fill_exports(void **exports)
{
    int (*f1)(cffi_pyobj_shim *) = cffi_exp_to_c_i8;
    int (*f2)(cffi_pyobj_shim *) = cffi_exp_to_c_u8;
    int (*f3)(cffi_pyobj_shim *) = cffi_exp_to_c_i16;
    int (*f4)(cffi_pyobj_shim *) = cffi_exp_to_c_u16;
    int (*f5)(cffi_pyobj_shim *) = cffi_exp_to_c_i32;
    unsigned int (*f6)(cffi_pyobj_shim *) = cffi_exp_to_c_u32;
    long long (*f7)(cffi_pyobj_shim *) = cffi_exp_to_c_i64;
    unsigned long long (*f8)(cffi_pyobj_shim *) = cffi_exp_to_c_u64;
    int (*f9)(cffi_pyobj_shim *) = cffi_exp_to_c_char;
    cffi_pyobj_shim *(*f10)(char *, cffi_ctype *) = cffi_exp_from_c_pointer;
    char *(*f11)(cffi_pyobj_shim *, cffi_ctype *) = cffi_exp_to_c_pointer;
    void (*f13)(void) = cffi_exp_restore_errno;
    void (*f14)(void) = cffi_exp_save_errno;
    cffi_pyobj_shim *(*f15)(char) = cffi_exp_from_c_char;
    cffi_pyobj_shim *(*f16)(char *, cffi_ctype *) = cffi_exp_from_c_deref;
    int (*f17)(char *, cffi_ctype *, cffi_pyobj_shim *) = cffi_exp_to_c;
    cffi_pyobj_shim *(*f18)(char *, cffi_ctype *) = cffi_exp_from_c_struct;
    wchar_t (*f19)(cffi_pyobj_shim *) = cffi_exp_to_c_wchar_t;
    cffi_pyobj_shim *(*f20)(wchar_t) = cffi_exp_from_c_wchar_t;
    long double (*f21)(cffi_pyobj_shim *) = cffi_exp_to_c_long_double;
    _Bool (*f22)(cffi_pyobj_shim *) = cffi_exp_to_c_bool;
    ptrdiff_t (*f23)(cffi_ctype *, cffi_pyobj_shim *, char **) = cffi_exp_prepare_ptr_arg;
    int (*f24)(char *, cffi_ctype *, cffi_pyobj_shim *) = cffi_exp_convert_array_from_obj;
    void (*f25)(void *, char *) = cffi_exp_call_python;
    int (*f26)(cffi_pyobj_shim *) = cffi_exp_to_c_wchar3216;
    cffi_pyobj_shim *(*f27)(int) = cffi_exp_from_c_wchar3216;
    exports[0] = NULL;
    CFFI_SET_EXPORT(exports, 1, f1); CFFI_SET_EXPORT(exports, 2, f2); CFFI_SET_EXPORT(exports, 3, f3);
    CFFI_SET_EXPORT(exports, 4, f4); CFFI_SET_EXPORT(exports, 5, f5); CFFI_SET_EXPORT(exports, 6, f6);
    CFFI_SET_EXPORT(exports, 7, f7); CFFI_SET_EXPORT(exports, 8, f8); CFFI_SET_EXPORT(exports, 9, f9);
    CFFI_SET_EXPORT(exports, 10, f10); CFFI_SET_EXPORT(exports, 11, f11);
    exports[12] = NULL;
    CFFI_SET_EXPORT(exports, 13, f13); CFFI_SET_EXPORT(exports, 14, f14); CFFI_SET_EXPORT(exports, 15, f15);
    CFFI_SET_EXPORT(exports, 16, f16); CFFI_SET_EXPORT(exports, 17, f17); CFFI_SET_EXPORT(exports, 18, f18);
    CFFI_SET_EXPORT(exports, 19, f19); CFFI_SET_EXPORT(exports, 20, f20); CFFI_SET_EXPORT(exports, 21, f21);
    CFFI_SET_EXPORT(exports, 22, f22); CFFI_SET_EXPORT(exports, 23, f23); CFFI_SET_EXPORT(exports, 24, f24);
    CFFI_SET_EXPORT(exports, 25, f25); CFFI_SET_EXPORT(exports, 26, f26); CFFI_SET_EXPORT(exports, 27, f27);
}

/* ---------- Resolving CFFI 1.0 type-context entries ---------- */

static cffi_ctype *cffi_resolve_ctx_type(cffi_compiled_ffi *cffi, int idx);

static cffi_ctype *cffi_resolve_ctx_op(cffi_compiled_ffi *cffi, cffi_opcode_t op)
{
    intptr_t arg = CFFI_GETARG(op);
    switch (CFFI_GETOP(op)) {
    case CFFI_OP_PRIMITIVE:
    case CFFI_OP_BITFIELD:
        return cffi_make_prim((int)arg);
    case CFFI_OP_NOOP:
    case CFFI_OP_TYPENAME:
        return cffi_resolve_ctx_type(cffi, (int)arg);
    case CFFI_OP_POINTER:
        return cffi_make_ptr(cffi_resolve_ctx_type(cffi, (int)arg));
    case CFFI_OP_OPEN_ARRAY:
    case CFFI_OP_ARRAY:
        return cffi_make_arr(cffi_resolve_ctx_type(cffi, (int)arg), -1);
    case CFFI_OP_STRUCT_UNION:
        return cffi_resolve_ctx_type(cffi, cffi->ctx->struct_unions[arg].type_index);
    case CFFI_OP_ENUM:
        return cffi_resolve_ctx_type(cffi, cffi->ctx->enums[arg].type_index);
    default:
        return cffi_make_void();
    }
}

static void cffi_complete_ctx_struct(cffi_compiled_ffi *cffi, cffi_ctype *ct, const struct cffi_struct_union_s *su)
{
    if ((su->flags & CFFI_F_OPAQUE) != 0 || su->size == (size_t)-1) return;
    ct->size = (int64_t)su->size;
    ct->align = (su->alignment > 0) ? (int64_t)su->alignment : 1;
    ct->is_packed = (su->flags & CFFI_F_PACKED) != 0;
    ct->is_complete = 1;
    ct->fields_cache = rt_val_none();
    if (su->num_fields > 0 && su->first_field_index >= 0) {
        ct->nfields = su->num_fields;
        ct->fields = (cffi_cfield **)rt_alloc_kind((size_t)su->num_fields * sizeof(cffi_cfield *), RT_GCK_PTRS);
        rt_gc_wb(&ct->fields);
        for (int fi = 0; fi < su->num_fields; fi++) {
            const struct cffi_field_s *fs = &cffi->ctx->fields[su->first_field_index + fi];
            cffi_cfield *cf = (cffi_cfield *)rt_obj_new(&cffi_cfield_class, sizeof(cffi_cfield));
            cf->name = fs->name ? cffi_strdup(fs->name) : "";
            cf->offset = (int64_t)fs->field_offset;
            cf->size = (int64_t)fs->field_size;
            cf->bitshift = -1;
            cf->bitsize = -1;
            if (CFFI_GETOP(fs->field_type_op) == CFFI_OP_BITFIELD) {
                cf->type = cffi_make_prim((int)CFFI_GETARG(fs->field_type_op));
                cf->bitsize = (int32_t)fs->field_size;
                cf->bitshift = 0;
            } else {
                cf->type = cffi_resolve_ctx_op(cffi, fs->field_type_op);
            }
            rt_gc_wb(cf);
            ct->fields[fi] = cf;
            rt_gc_wb(&ct->fields[fi]);
        }
    }
}

static cffi_ctype *cffi_resolve_ctx_enum(cffi_compiled_ffi *cffi, const struct cffi_enum_s *en)
{
    char full[256];
    int64_t count = 0;
    if (en->name && en->name[0] == '$') snprintf(full, sizeof full, "%s", en->name + 1);
    else snprintf(full, sizeof full, "enum %s", en->name ? en->name : "");
    if (en->enumerators && en->enumerators[0] != '\0') {
        count = 1;
        for (const char *p = en->enumerators; *p; p++) if (*p == ',') count++;
    }
    const char **enames = count > 0 ? (const char **)rt_alloc((size_t)count * sizeof(const char *)) : NULL;
    int64_t *evals = count > 0 ? (int64_t *)rt_alloc((size_t)count * sizeof(int64_t)) : NULL;
    const char *p = en->enumerators;
    for (int64_t i = 0; i < count; i++) {
        const char *comma = strchr(p, ',');
        size_t elen = comma ? (size_t)(comma - p) : strlen(p);
        char *nm = (char *)rt_alloc(elen + 1u);
        memcpy(nm, p, elen);
        nm[elen] = '\0';
        enames[i] = nm;
        evals[i] = i;
        int gi = cffi_bsearch_global(cffi->ctx, nm);
        unsigned char gop = gi >= 0 ? CFFI_GETOP(cffi->ctx->globals[gi].type_op) : 0;
        if (gop == CFFI_OP_CONSTANT_INT || gop == CFFI_OP_ENUM) {
            evals[i] = cffi_to_i64(cffi_eval_const_int(&cffi->ctx->globals[gi]));
        }
        p = comma ? comma + 1 : p + elen;
    }
    return cffi_make_enum(full, enames, evals, count, cffi_make_prim(en->type_prim));
}

static cffi_ctype *cffi_resolve_ctx_func(cffi_compiled_ffi *cffi, int idx, intptr_t arg)
{
    cffi_ctype *res = cffi_resolve_ctx_type(cffi, (int)arg);
    int end = idx + 1;
    int has_va = 0;
    int abi = CFFI_ABI_DEFAULT;
    while (end < cffi->num_types) {
        cffi_opcode_t eop = cffi->ctx->types[end];
        if ((((uintptr_t)eop) & 1u) != 0u && CFFI_GETOP(eop) == CFFI_OP_FUNCTION_END) {
            intptr_t earg = CFFI_GETARG(eop);
            has_va = (earg & 1) != 0;
            abi = (earg >= 2) ? (int)(earg >> 1) : CFFI_ABI_DEFAULT;
            break;
        }
        end++;
    }
    int64_t nargs = (int64_t)(end - (idx + 1));
    cffi_ctype **args = nargs > 0 ? (cffi_ctype **)rt_alloc((size_t)nargs * sizeof(cffi_ctype *)) : NULL;
    for (int64_t i = 0; i < nargs; i++) args[i] = cffi_resolve_ctx_type(cffi, idx + 1 + (int)i);
    return cffi_make_func(args, nargs, res, has_va, abi);
}

static cffi_ctype *cffi_resolve_ctx_type(cffi_compiled_ffi *cffi, int idx)
{
    if (idx < 0 || idx >= cffi->num_types) return cffi_make_void();
    if (cffi->types[idx]) return cffi->types[idx];
    cffi_opcode_t op = cffi->ctx->types[idx];
    if ((((uintptr_t)op) & 1u) == 0u) {
        cffi->types[idx] = (cffi_ctype *)op;
        return (cffi_ctype *)op;
    }
    intptr_t arg = CFFI_GETARG(op);
    cffi_ctype *ct = NULL;
    switch (CFFI_GETOP(op)) {
    case CFFI_OP_PRIMITIVE:
        ct = cffi_make_prim((int)arg);
        break;
    case CFFI_OP_NOOP:
        ct = cffi_resolve_ctx_type(cffi, (int)arg);
        break;
    case CFFI_OP_POINTER:
        ct = cffi_make_ptr(cffi_resolve_ctx_type(cffi, (int)arg));
        break;
    case CFFI_OP_ARRAY: {
        cffi_ctype *item = cffi_resolve_ctx_type(cffi, (int)arg);
        int64_t len = (idx + 1 < cffi->num_types) ? (int64_t)(uintptr_t)cffi->ctx->types[idx + 1] : -1;
        ct = cffi_make_arr(item, len);
        break;
    }
    case CFFI_OP_OPEN_ARRAY:
        ct = cffi_make_arr(cffi_resolve_ctx_type(cffi, (int)arg), -1);
        break;
    case CFFI_OP_STRUCT_UNION: {
        const struct cffi_struct_union_s *su = &cffi->ctx->struct_unions[arg];
        int is_union = (su->flags & CFFI_F_UNION) != 0;
        char full[256];
        if (su->name && su->name[0] == '$') snprintf(full, sizeof full, "%s", su->name + 1);
        else snprintf(full, sizeof full, "%s %s", is_union ? "union" : "struct", su->name ? su->name : "");
        ct = cffi_make_struct_or_union(full, is_union);
        cffi->types[idx] = ct; /* break recursive cycles before resolving field types */
        cffi_complete_ctx_struct(cffi, ct, su);
        return ct;
    }
    case CFFI_OP_ENUM:
        ct = cffi_resolve_ctx_enum(cffi, &cffi->ctx->enums[arg]);
        break;
    case CFFI_OP_FUNCTION:
        ct = cffi_resolve_ctx_func(cffi, idx, arg);
        break;
    default:
        ct = cffi_make_void();
        break;
    }
    cffi->types[idx] = ct;
    return ct;
}

/* ---------- Compiled `.so` function wrappers and `Lib` ---------- */

static rt_val cffi_bltn_call(rt_val *a, int64_t n)
{
    cffi_bltn_fn_obj *fn = (cffi_bltn_fn_obj *)rt_val_obj_ptr(a[0]);
    rt_tuple *pos = (n > 1 && rt_val_is_tuple(a[1])) ? rt_val_tuple_ptr(a[1]) : NULL;
    int64_t nargs = pos ? pos->len : 0;
    cffi_pyobj_shim *(*wfn)(void *, cffi_pyobj_shim *) = NULL;
    cffi_pyobj_shim *res_obj = NULL;
    cffi_pyobj_shim *arg_box = NULL;
    int mark = cffi_nborrowed;
    memcpy(&wfn, &fn->wrapper_fn, sizeof wfn);
    rt_cffi_shim_clear_err();
    if (fn->op_kind == CFFI_OP_CPYTHON_BLTN_N) {
        if (nargs != 0) rt_fail_fmt("TypeError", "%s() takes no arguments (%lld given)", fn->name, (long long)nargs);
        res_obj = wfn(NULL, NULL);
    } else if (fn->op_kind == CFFI_OP_CPYTHON_BLTN_O) {
        if (nargs != 1) rt_fail_fmt("TypeError", "%s() takes exactly one argument (%lld given)", fn->name, (long long)nargs);
        arg_box = rt_cffi_shim_box(pos->items[0]);
        res_obj = wfn(NULL, arg_box);
    } else {
        arg_box = rt_cffi_shim_box(pos ? rt_val_tuple(pos) : rt_val_tuple(rt_tuple_new(0)));
        res_obj = wfn(NULL, arg_box);
    }
    while (cffi_nborrowed > mark) cffi_shim_decref(cffi_borrowed[--cffi_nborrowed]);
    cffi_shim_decref(arg_box);
    if (!res_obj || rt_cffi_shim_has_err()) {
        cffi_shim_decref(res_obj);
        cffi_shim_rethrow();
        rt_fail_fmt("RuntimeError", "call to CFFI function '%s' failed", fn->name);
    }
    rt_val ret = cffi_shim_unbox(res_obj);
    cffi_shim_decref(res_obj);
    return ret;
}

static rt_val cffi_bltn_repr(rt_val *a, int64_t n)
{
    char buf[200];
    (void)n;
    snprintf(buf, sizeof buf, "<built-in function %s>", ((cffi_bltn_fn_obj *)rt_val_obj_ptr(a[0]))->name);
    return sys_cstr(buf);
}

static rt_val cffi_eval_const_int(const struct cffi_global_s *g)
{
    int (*getconst)(unsigned long long *) = NULL;
    unsigned long long val = 0;
    memcpy(&getconst, &g->address, sizeof getconst);
    int neg = getconst(&val);
    if (neg) return rt_val_int((rt_int)(long long)val);
    return cffi_u64_to_val((uint64_t)val);
}

static void *cffi_global_addr(const struct cffi_global_s *g, int op)
{
    if (op == CFFI_OP_GLOBAL_VAR_F) {
        void *(*getaddr)(void) = NULL;
        memcpy(&getaddr, &g->address, sizeof getaddr);
        return getaddr();
    }
    return g->address;
}

static rt_val cffi_lib_resolve_global(cffi_lib_obj *lib, int gi)
{
    const struct cffi_global_s *g = &lib->cffi->ctx->globals[gi];
    unsigned char op = CFFI_GETOP(g->type_op);
    intptr_t arg = CFFI_GETARG(g->type_op);
    switch (op) {
    case CFFI_OP_CPYTHON_BLTN_V:
    case CFFI_OP_CPYTHON_BLTN_N:
    case CFFI_OP_CPYTHON_BLTN_O: {
        cffi_bltn_fn_obj *fn = (cffi_bltn_fn_obj *)rt_obj_new(&cffi_bltn_fn_class, sizeof(cffi_bltn_fn_obj));
        fn->name = g->name;
        fn->ct = cffi_resolve_ctx_type(lib->cffi, (int)arg);
        fn->wrapper_fn = g->address;
        fn->direct_fn = g->size_or_direct_fn;
        fn->op_kind = (int)op;
        rt_gc_wb(fn);
        return rt_val_obj(&fn->hdr);
    }
    case CFFI_OP_CONSTANT_INT:
    case CFFI_OP_ENUM:
        return cffi_eval_const_int(g);
    case CFFI_OP_CONSTANT: {
        int (*getconst)(unsigned long long *) = NULL;
        union { unsigned long long ull; unsigned char raw[64]; } buf;
        cffi_ctype *ct = cffi_resolve_ctx_type(lib->cffi, (int)arg);
        memset(&buf, 0, sizeof buf);
        memcpy(&getconst, &g->address, sizeof getconst);
        (void)getconst((unsigned long long *)buf.raw);
        return cffi_read_c_value(ct, buf.raw, rt_val_none());
    }
    case CFFI_OP_GLOBAL_VAR:
    case CFFI_OP_GLOBAL_VAR_F: {
        cffi_ctype *ct = cffi_resolve_ctx_type(lib->cffi, (int)arg);
        return cffi_read_c_value(ct, (const unsigned char *)cffi_global_addr(g, op), rt_val_obj(&lib->hdr));
    }
    default:
        return rt_val_none();
    }
}

static int cffi_bsearch_global(const struct cffi_type_context_s *ctx, const char *name)
{
    int lo = 0, hi = ctx->num_globals - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        int cmp = strcmp(ctx->globals[mid].name, name);
        if (cmp == 0) return mid;
        if (cmp < 0) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

static rt_val cffi_lib_getattr(rt_val *a, int64_t n)
{
    cffi_lib_obj *lib = (cffi_lib_obj *)rt_val_obj_ptr(a[0]);
    rt_val cached;
    if (n != 2) rt_fail("TypeError", "__getattr__ expects 1 argument");
    const char *name = cffi_str_cstr(a[1], "attribute name");
    if (rt_dict_lookup(lib->cache, a[1], &cached)) return cached;
    int gi = cffi_bsearch_global(lib->cffi->ctx, name);
    if (gi < 0) {
        rt_fail_fmt("AttributeError", "cffi library '%s' has no function, constant or global variable named '%s'",
                    lib->cffi->mod_name ? lib->cffi->mod_name : "", name);
    }
    unsigned char op = CFFI_GETOP(lib->cffi->ctx->globals[gi].type_op);
    rt_val v = cffi_lib_resolve_global(lib, gi);
    if (op != CFFI_OP_GLOBAL_VAR && op != CFFI_OP_GLOBAL_VAR_F) rt_dict_set(lib->cache, a[1], v);
    return v;
}

static rt_val cffi_lib_setattr(rt_val *a, int64_t n)
{
    cffi_lib_obj *lib = (cffi_lib_obj *)rt_val_obj_ptr(a[0]);
    if (n != 3) rt_fail("TypeError", "__setattr__ expects 2 arguments");
    const char *name = cffi_str_cstr(a[1], "attribute name");
    int gi = cffi_bsearch_global(lib->cffi->ctx, name);
    if (gi >= 0) {
        const struct cffi_global_s *g = &lib->cffi->ctx->globals[gi];
        unsigned char op = CFFI_GETOP(g->type_op);
        if (op == CFFI_OP_GLOBAL_VAR || op == CFFI_OP_GLOBAL_VAR_F) {
            cffi_ctype *ct = cffi_resolve_ctx_type(lib->cffi, (int)CFFI_GETARG(g->type_op));
            cffi_write_c_value(ct, (unsigned char *)cffi_global_addr(g, op), a[2], a[0]);
            return rt_val_none();
        }
    }
    rt_fail_fmt("AttributeError", "cannot write attribute '%s' of cffi library", name);
}

static rt_val cffi_lib_dir(rt_val *a, int64_t n)
{
    cffi_lib_obj *lib = (cffi_lib_obj *)rt_val_obj_ptr(a[0]);
    rt_list *lst = rt_list_new();
    (void)n;
    for (int i = 0; i < lib->cffi->ctx->num_globals; i++) rt_list_append(lst, sys_cstr(lib->cffi->ctx->globals[i].name));
    return rt_val_list(lst);
}

/* ---------- Declaration parser for API-mode C type strings ---------- */

static cffi_ctype *cffi_lookup_named_type(cffi_compiled_ffi *cffi, const char *name, int kind_hint)
{
    const struct cffi_type_context_s *ctx = cffi->ctx;
    if (!ctx) return NULL;
    if (kind_hint == 0) {
        int lo = 0, hi = ctx->num_typenames - 1;
        while (lo <= hi) {
            int mid = lo + (hi - lo) / 2;
            int cmp = strcmp(ctx->typenames[mid].name, name);
            if (cmp == 0) return cffi_resolve_ctx_type(cffi, ctx->typenames[mid].type_index);
            if (cmp < 0) lo = mid + 1;
            else hi = mid - 1;
        }
    }
    if (kind_hint != 3) {
        for (int i = 0; i < ctx->num_struct_unions; i++) {
            const struct cffi_struct_union_s *su = &ctx->struct_unions[i];
            int is_u = (su->flags & CFFI_F_UNION) != 0;
            if ((kind_hint == 1 && is_u) || (kind_hint == 2 && !is_u)) continue;
            const char *sname = (su->name && su->name[0] == '$') ? su->name + 1 : su->name;
            if (sname && strcmp(sname, name) == 0) return cffi_resolve_ctx_type(cffi, su->type_index);
        }
    }
    if (kind_hint == 0 || kind_hint == 3) {
        for (int i = 0; i < ctx->num_enums; i++) {
            const char *ename = (ctx->enums[i].name && ctx->enums[i].name[0] == '$') ? ctx->enums[i].name + 1 : ctx->enums[i].name;
            if (ename && strcmp(ename, name) == 0) return cffi_resolve_ctx_type(cffi, ctx->enums[i].type_index);
        }
    }
    return NULL;
}

static int cffi_word_is(const char *start, size_t tlen, const char *w)
{
    return tlen == strlen(w) && memcmp(start, w, tlen) == 0;
}

static cffi_ctype *cffi_parse_cdecl(cffi_compiled_ffi *cffi, const char *cdecl)
{
    rt_val cached;
    if (cffi->type_cache && rt_dict_lookup(cffi->type_cache, sys_cstr(cdecl), &cached)) return (cffi_ctype *)rt_val_obj_ptr(cached);
    const char *p = cdecl;
    char base[128];
    size_t blen = 0;
    int kind_hint = 0;
    while (*p && isspace((unsigned char)*p)) p++;
    while (*p && *p != '*' && *p != '[' && *p != '(' && *p != ')') {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p || *p == '*' || *p == '[' || *p == '(' || *p == ')') break;
        const char *start = p;
        while (*p && (isalnum((unsigned char)*p) || *p == '_')) p++;
        size_t tlen = (size_t)(p - start);
        if (tlen == 0) break;
        if (cffi_word_is(start, tlen, "const") || cffi_word_is(start, tlen, "volatile") || cffi_word_is(start, tlen, "restrict")) continue;
        if (blen == 0 && cffi_word_is(start, tlen, "struct")) { kind_hint = 1; continue; }
        if (blen == 0 && cffi_word_is(start, tlen, "union")) { kind_hint = 2; continue; }
        if (blen == 0 && cffi_word_is(start, tlen, "enum")) { kind_hint = 3; continue; }
        if (blen > 0 && blen + 1u < sizeof base) base[blen++] = ' ';
        if (blen + tlen < sizeof base) { memcpy(base + blen, start, tlen); blen += tlen; }
    }
    base[blen] = '\0';
    cffi_ctype *ct = NULL;
    if (kind_hint == 0) {
        int pid = cffi_prim_id_from_name(base);
        if (pid >= 0) ct = cffi_make_prim(pid);
    }
    if (!ct) ct = cffi_lookup_named_type(cffi, base, kind_hint);
    if (!ct) rt_fail_fmt("ffi.error", "unknown type: %s", cdecl);
    for (;;) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '*') { p++; ct = cffi_make_ptr(ct); continue; }
        if (strncmp(p, "const", 5) == 0 && !isalnum((unsigned char)p[5]) && p[5] != '_') { p += 5; continue; }
        if (*p == '[') {
            int64_t alen = -1;
            p++;
            while (*p && isspace((unsigned char)*p)) p++;
            if (*p != ']') {
                char *endp = NULL;
                alen = (int64_t)strtoll(p, &endp, 0);
                p = endp ? endp : p;
                while (*p && isspace((unsigned char)*p)) p++;
            }
            if (*p == ']') p++;
            ct = cffi_make_arr(ct, alen);
            continue;
        }
        break;
    }
    if (cffi->type_cache) rt_dict_set(cffi->type_cache, sys_cstr(cdecl), rt_val_obj(&ct->hdr));
    return ct;
}

static cffi_ctype *cffi_resolve_type_arg(cffi_compiled_ffi *cffi, rt_val arg)
{
    if (cffi_is_ctype(arg)) return (cffi_ctype *)rt_val_obj_ptr(arg);
    if (rt_val_is_str(arg)) return cffi_parse_cdecl(cffi, cffi_str_cstr(arg, "cdecl"));
    rt_fail_fmt("TypeError", "expected a CType or string cdecl, not %s", tag_name(arg));
}

/* ---------- Module-level `_cffi_backend` functions ---------- */

static rt_val cffi_fn_new_void_type(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_obj(&cffi_make_void()->hdr); }

static rt_val cffi_fn_new_primitive_type(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "new_primitive_type() takes 1 argument");
    const char *name = cffi_str_cstr(a[0], "primitive name");
    int pid = cffi_prim_id_from_name(name);
    if (pid < 0) rt_fail_fmt("KeyError", "unknown primitive type '%s'", name);
    return rt_val_obj(&cffi_make_prim(pid)->hdr);
}

static rt_val cffi_fn_new_pointer_type(rt_val *a, int64_t n)
{
    if (n != 1 || !cffi_is_ctype(a[0])) rt_fail("TypeError", "new_pointer_type() requires a CType");
    return rt_val_obj(&cffi_make_ptr((cffi_ctype *)rt_val_obj_ptr(a[0]))->hdr);
}

static rt_val cffi_fn_new_array_type(rt_val *a, int64_t n)
{
    if (n != 2 || !cffi_is_ctype(a[0])) rt_fail("TypeError", "new_array_type() requires (CType, length)");
    cffi_ctype *p = (cffi_ctype *)rt_val_obj_ptr(a[0]);
    cffi_ctype *item = (p->kind == CFFI_K_POINTER && p->item) ? p->item : p;
    return rt_val_obj(&cffi_make_arr(item, rt_val_is_none(a[1]) ? -1 : cffi_to_i64(a[1]))->hdr);
}

static rt_val cffi_fn_new_struct_type(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "new_struct_type() takes 1 argument");
    return rt_val_obj(&cffi_make_struct_or_union(cffi_str_cstr(a[0], "struct name"), 0)->hdr);
}

static rt_val cffi_fn_new_union_type(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "new_union_type() takes 1 argument");
    return rt_val_obj(&cffi_make_struct_or_union(cffi_str_cstr(a[0], "union name"), 1)->hdr);
}

static rt_val cffi_fn_complete_struct_or_union(rt_val *a, int64_t n)
{
    if (n < 2 || !cffi_is_ctype(a[0])) rt_fail("TypeError", "complete_struct_or_union() requires (CType, fields, ...)");
    cffi_ctype *ct = (cffi_ctype *)rt_val_obj_ptr(a[0]);
    int is_union = (ct->kind == CFFI_K_UNION);
    int64_t totalsize = (n >= 4 && !rt_val_is_none(a[3])) ? cffi_to_i64(a[3]) : -1;
    int64_t totalalign = (n >= 5 && !rt_val_is_none(a[4])) ? cffi_to_i64(a[4]) : -1;
    int64_t sflags = (n >= 6 && !rt_val_is_none(a[5])) ? cffi_to_i64(a[5]) : 0;
    int64_t pack = (n >= 7 && !rt_val_is_none(a[6])) ? cffi_to_i64(a[6]) : 0;
    if ((sflags & 4) != 0 && pack == 0) pack = 1;
    rt_list *lst = rt_val_list_ptr(rt_iter_collect(rt_val_iter(a[1])));
    int64_t nf = lst->len;
    int64_t offset = 0, max_align = 1, max_size = 0;
    ct->fields = nf > 0 ? (cffi_cfield **)rt_alloc_kind((size_t)nf * sizeof(cffi_cfield *), RT_GCK_PTRS) : NULL;
    rt_gc_wb(&ct->fields);
    ct->nfields = nf;
    for (int64_t i = 0; i < nf; i++) {
        rt_list *fl = rt_val_list_ptr(rt_iter_collect(rt_val_iter(rt_list_item(lst, i))));
        const char *fname = cffi_str_cstr(rt_list_item(fl, 0), "field name");
        cffi_ctype *ftype = (cffi_ctype *)rt_val_obj_ptr(rt_list_item(fl, 1));
        int64_t bitsize = (fl->len >= 3) ? cffi_to_i64(rt_list_item(fl, 2)) : -1;
        int64_t foff = (fl->len >= 4) ? cffi_to_i64(rt_list_item(fl, 3)) : -1;
        int64_t falign = ftype->align > 0 ? ftype->align : 1;
        if (pack > 0 && falign > pack) falign = pack;
        if (falign > max_align) max_align = falign;
        cffi_cfield *cf = (cffi_cfield *)rt_obj_new(&cffi_cfield_class, sizeof(cffi_cfield));
        cf->name = fname;
        cf->type = ftype;
        cf->size = ftype->size;
        cf->bitsize = (int32_t)bitsize;
        cf->bitshift = (bitsize >= 0) ? 0 : -1;
        if (foff >= 0) {
            cf->offset = foff;
            if (!is_union && ftype->size >= 0 && foff + ftype->size > offset) offset = foff + ftype->size;
        } else if (is_union) {
            cf->offset = 0;
        } else {
            offset = (offset + falign - 1) & ~(falign - 1);
            cf->offset = offset;
            if (ftype->size > 0) offset += ftype->size;
        }
        if (ftype->size > max_size) max_size = ftype->size;
        rt_gc_wb(cf);
        ct->fields[i] = cf;
        rt_gc_wb(&ct->fields[i]);
    }
    int64_t final_align = (totalalign > 0) ? totalalign : max_align;
    int64_t raw_size = is_union ? max_size : offset;
    ct->size = (totalsize >= 0) ? totalsize : ((raw_size + final_align - 1) & ~(final_align - 1));
    ct->align = final_align;
    ct->is_packed = (pack > 0);
    ct->is_complete = 1;
    ct->fields_cache = rt_val_none();
    ct->ffi_t = NULL;
    return rt_val_none();
}

static rt_val cffi_fn_new_enum_type(rt_val *a, int64_t n)
{
    if (n != 4) rt_fail("TypeError", "new_enum_type() takes 4 arguments");
    const char *name = cffi_str_cstr(a[0], "enum name");
    rt_list *nlst = rt_val_list_ptr(rt_iter_collect(rt_val_iter(a[1])));
    rt_list *vlst = rt_val_list_ptr(rt_iter_collect(rt_val_iter(a[2])));
    cffi_ctype *basetype = cffi_is_ctype(a[3]) ? (cffi_ctype *)rt_val_obj_ptr(a[3]) : cffi_make_prim(CFFI_PRIM_INT);
    int64_t cnt = nlst->len;
    const char **enames = cnt > 0 ? (const char **)rt_alloc((size_t)cnt * sizeof(const char *)) : NULL;
    int64_t *evals = cnt > 0 ? (int64_t *)rt_alloc((size_t)cnt * sizeof(int64_t)) : NULL;
    for (int64_t i = 0; i < cnt; i++) {
        enames[i] = cffi_str_cstr(rt_list_item(nlst, i), "enumerator");
        evals[i] = cffi_to_i64(rt_list_item(vlst, i));
    }
    return rt_val_obj(&cffi_make_enum(name, enames, evals, cnt, basetype)->hdr);
}

static rt_val cffi_fn_new_function_type(rt_val *a, int64_t n)
{
    if (n < 3 || n > 4) rt_fail("TypeError", "new_function_type() takes 3 or 4 arguments");
    rt_list *alst = rt_val_list_ptr(rt_iter_collect(rt_val_iter(a[0])));
    int64_t nargs = alst->len;
    cffi_ctype **args = nargs > 0 ? (cffi_ctype **)rt_alloc((size_t)nargs * sizeof(cffi_ctype *)) : NULL;
    for (int64_t i = 0; i < nargs; i++) args[i] = (cffi_ctype *)rt_val_obj_ptr(rt_list_item(alst, i));
    return rt_val_obj(&cffi_make_func(args, nargs, (cffi_ctype *)rt_val_obj_ptr(a[1]), rt_val_truthy(a[2]) ? 1 : 0,
                                      (n >= 4) ? (int)cffi_to_i64(a[3]) : CFFI_ABI_DEFAULT)->hdr);
}

static rt_val cffi_do_newp(cffi_ctype *ct, rt_val init)
{
    if (ct->kind == CFFI_K_POINTER) {
        cffi_ctype *item = ct->item;
        if (!item || item->size < 0) rt_fail_fmt("TypeError", "cannot allocate pointer to incomplete type '%s'", ct->cname);
        cffi_cdata *cd = cffi_cdata_new(ct, NULL, item->size, 1, rt_val_none());
        cffi_init_buffer(item, cd->data, item->size, init, cffi_cdata_val(cd));
        return cffi_cdata_val(cd);
    }
    if (ct->kind == CFFI_K_ARRAY) {
        cffi_ctype *elem = ct->item;
        int64_t count = ct->length;
        if (!elem || elem->size < 0) rt_fail_fmt("TypeError", "cannot allocate array of incomplete type '%s'", ct->cname);
        if (count < 0) {
            if (rt_val_is_int(init) || rt_val_is_bool(init)) {
                count = cffi_to_i64(init);
                init = rt_val_none();
            } else if (rt_val_is_bytes(init) && elem->is_char) {
                count = rt_val_bytes_ptr(init)->len + 1;
            } else {
                init = rt_iter_collect(rt_val_iter(init));
                count = rt_val_list_ptr(init)->len;
            }
            if (count < 0) rt_fail("ValueError", "negative array length");
        }
        cffi_ctype *act = (ct->length < 0) ? ct : cffi_make_arr(elem, count);
        cffi_cdata *cd = cffi_cdata_new(act, NULL, count * elem->size, 1, rt_val_none());
        cd->arr_len = count;
        cffi_init_buffer((ct->length < 0) ? cffi_make_arr(elem, count) : act, cd->data, count * elem->size, init, cffi_cdata_val(cd));
        return cffi_cdata_val(cd);
    }
    rt_fail_fmt("TypeError", "expected a pointer or array ctype, got '%s'", ct->cname);
}

static rt_val cffi_fn_newp(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2 || !cffi_is_ctype(a[0])) rt_fail("TypeError", "newp() requires (CType[, init])");
    return cffi_do_newp((cffi_ctype *)rt_val_obj_ptr(a[0]), (n == 2) ? a[1] : rt_val_none());
}

static rt_val cffi_do_cast(cffi_ctype *ct, rt_val src)
{
    if (ct->kind == CFFI_K_POINTER || ct->kind == CFFI_K_FUNCTION) {
        void *p = NULL;
        if (cffi_is_cdata(src)) {
            cffi_cdata *sc = (cffi_cdata *)rt_val_obj_ptr(src);
            if (cffi_is_pointer_like(sc->ct)) p = sc->data;
            else p = (void *)(uintptr_t)cffi_to_u64(cffi_read_c_value(sc->ct, sc->data, rt_val_none()));
        } else if (cffi_is_bltn(src)) {
            p = ((cffi_bltn_fn_obj *)rt_val_obj_ptr(src))->direct_fn;
        } else if (!rt_val_is_none(src)) {
            p = (void *)(uintptr_t)cffi_to_u64(src);
        }
        return cffi_cdata_val(cffi_cdata_new(ct, (unsigned char *)p, 0, 0, cffi_is_cdata(src) ? src : rt_val_none()));
    }
    if (ct->kind == CFFI_K_PRIMITIVE || ct->kind == CFFI_K_ENUM) {
        cffi_cdata *cd = cffi_cdata_new(ct, NULL, ct->size, 1, rt_val_none());
        if (cffi_is_cdata(src)) {
            cffi_cdata *sc = (cffi_cdata *)rt_val_obj_ptr(src);
            if (cffi_is_pointer_like(sc->ct)) src = cffi_u64_to_val((uint64_t)(uintptr_t)sc->data);
            else src = cffi_read_c_value(sc->ct, sc->data, rt_val_none());
        }
        if (rt_val_is_float(src) && !(ct->kind == CFFI_K_PRIMITIVE && ct->is_float)) {
            double dv = (double)rt_val_flt(src);
            if (dv != dv) rt_fail("ValueError", "cannot convert float NaN to integer");
            if (dv >= 9.2e18 || dv <= -9.2e18) rt_fail("OverflowError", "float out of range for cast");
            src = rt_val_int((rt_int)dv);
        }
        cffi_write_c_value(ct, cd->data, src, rt_val_none());
        return cffi_cdata_val(cd);
    }
    rt_fail_fmt("TypeError", "cannot cast to '%s'", ct->cname);
}

static rt_val cffi_fn_cast(rt_val *a, int64_t n)
{
    if (n != 2 || !cffi_is_ctype(a[0])) rt_fail("TypeError", "cast() requires (CType, source)");
    return cffi_do_cast((cffi_ctype *)rt_val_obj_ptr(a[0]), a[1]);
}

static rt_val cffi_fn_typeof(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "typeof() takes 1 argument");
    if (cffi_is_cdata(a[0])) return rt_val_obj(&((cffi_cdata *)rt_val_obj_ptr(a[0]))->ct->hdr);
    if (cffi_is_bltn(a[0])) return rt_val_obj(&((cffi_bltn_fn_obj *)rt_val_obj_ptr(a[0]))->ct->hdr);
    if (cffi_is_ctype(a[0])) return a[0];
    rt_fail_fmt("TypeError", "expected a cdata object, got '%s'", tag_name(a[0]));
}

static rt_val cffi_fn_sizeof(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "sizeof() takes 1 argument");
    if (cffi_is_cdata(a[0])) {
        cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
        if (cd->is_own && cd->own_size >= 0) return rt_val_int((rt_int)cd->own_size);
        if (cd->ct->size >= 0) return rt_val_int((rt_int)cd->ct->size);
        rt_fail("TypeError", "cdata size is unknown");
    }
    if (cffi_is_ctype(a[0])) {
        cffi_ctype *ct = (cffi_ctype *)rt_val_obj_ptr(a[0]);
        if (ct->size < 0) rt_fail_fmt("TypeError", "ctype '%s' is of unknown size", ct->cname);
        return rt_val_int((rt_int)ct->size);
    }
    rt_fail("TypeError", "expected a cdata or CType");
}

static rt_val cffi_fn_alignof(rt_val *a, int64_t n)
{
    if (n != 1 || !cffi_is_ctype(a[0])) rt_fail("TypeError", "alignof() requires a CType");
    cffi_ctype *ct = (cffi_ctype *)rt_val_obj_ptr(a[0]);
    if (!ct->is_complete) rt_fail_fmt("TypeError", "ctype '%s' is incomplete", ct->cname);
    return rt_val_int((rt_int)ct->align);
}

static rt_val cffi_fn_typeoffsetof(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3 || !cffi_is_ctype(a[0])) rt_fail("TypeError", "typeoffsetof() requires (CType, field_or_index)");
    cffi_ctype *ct = (cffi_ctype *)rt_val_obj_ptr(a[0]);
    if (ct->kind == CFFI_K_POINTER && ct->item) ct = ct->item;
    if (rt_val_is_str(a[1])) {
        const char *fname = cffi_str_cstr(a[1], "field name");
        cffi_cfield *f = cffi_find_field(ct, fname);
        if (!f) rt_fail_fmt("KeyError", "field '%s' not found in '%s'", fname, ct->cname);
        rt_val res[2] = { rt_val_obj(&f->type->hdr), rt_val_int((rt_int)f->offset) };
        return rt_val_tuple(rt_tuple_from(2, res));
    }
    int64_t idx = cffi_to_i64(a[1]);
    if (ct->kind == CFFI_K_ARRAY && ct->item && ct->item->size >= 0) {
        rt_val res[2] = { rt_val_obj(&ct->item->hdr), rt_val_int((rt_int)(idx * ct->item->size)) };
        return rt_val_tuple(rt_tuple_from(2, res));
    }
    rt_fail("TypeError", "invalid typeoffsetof arguments");
}

static rt_val cffi_fn_rawaddressof(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3 || !cffi_is_ctype(a[0]) || !cffi_is_cdata(a[1])) rt_fail("TypeError", "rawaddressof() requires (CType, cdata[, offset])");
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[1]);
    int64_t off = (n == 3 && !rt_val_is_none(a[2])) ? cffi_to_i64(a[2]) : 0;
    return cffi_cdata_val(cffi_cdata_new((cffi_ctype *)rt_val_obj_ptr(a[0]), cd->data + off, 0, 0, a[1]));
}

static rt_val cffi_fn_string(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2 || !cffi_is_cdata(a[0])) rt_fail("TypeError", "string() requires (cdata[, maxlen])");
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    int64_t maxlen = (n == 2) ? cffi_to_i64(a[1]) : -1;
    if (cd->ct->kind == CFFI_K_ENUM) {
        int64_t iv = cffi_to_i64(cffi_read_c_value(cd->ct, cd->data, rt_val_none()));
        char buf[64];
        for (int64_t i = 0; i < cd->ct->nenums; i++) if (cd->ct->enum_vals[i] == iv) return sys_cstr(cd->ct->enum_names[i]);
        snprintf(buf, sizeof buf, "%lld", (long long)iv);
        return sys_cstr(buf);
    }
    if (!cd->data) rt_fail("RuntimeError", "cannot use string() on NULL pointer");
    cffi_ctype *elem = (cd->ct->kind == CFFI_K_POINTER || cd->ct->kind == CFFI_K_ARRAY) ? cd->ct->item : cd->ct;
    int64_t cap = (cd->ct->kind == CFFI_K_ARRAY && cd->arr_len >= 0) ? cd->arr_len : -1;
    if (maxlen >= 0 && (cap < 0 || maxlen < cap)) cap = maxlen;
    if (elem && elem->is_wchar) {
        size_t mark = g_sb.len;
        for (int64_t i = 0; cap < 0 || i < cap; i++) {
            uint32_t cp = 0;
            if (elem->size == 2) { uint16_t u; memcpy(&u, cd->data + i * 2, 2); cp = u; }
            else { memcpy(&cp, cd->data + i * 4, 4); }
            if (cp == 0) break;
            sb_cp(cp);
        }
        return rt_val_str(sb_take(mark));
    }
    int64_t len = 0;
    while ((cap < 0 || len < cap) && cd->data[len] != '\0') len++;
    return rt_bytes_from(cd->data, len);
}

static rt_val cffi_fn_unpack(rt_val *a, int64_t n)
{
    if (n != 2 || !cffi_is_cdata(a[0])) rt_fail("TypeError", "unpack() requires (cdata, length)");
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    int64_t length = cffi_to_i64(a[1]);
    cffi_ctype *elem = (cd->ct->kind == CFFI_K_POINTER || cd->ct->kind == CFFI_K_ARRAY) ? cd->ct->item : NULL;
    if (length < 0) rt_fail("ValueError", "negative length");
    if (!elem || elem->size < 0) rt_fail("TypeError", "cannot unpack incomplete type");
    if (elem->is_char) return rt_bytes_from(cd->data, length);
    rt_list *lst = rt_list_new();
    for (int64_t i = 0; i < length; i++) rt_list_append(lst, cffi_read_c_value(elem, cd->data + i * elem->size, a[0]));
    return rt_val_list(lst);
}

static rt_val cffi_fn_from_buffer(rt_val *a, int64_t n)
{
    const unsigned char *p = NULL;
    int64_t blen = 0;
    if (n < 2 || n > 3 || !cffi_is_ctype(a[0])) rt_fail("TypeError", "from_buffer() requires (CType, buffer[, require_writable])");
    cffi_ctype *ct = (cffi_ctype *)rt_val_obj_ptr(a[0]);
    if (!by_flat(a[1], &p, &blen)) rt_fail_fmt("TypeError", "from_buffer() cannot return the address of a '%s' object", tag_name(a[1]));
    if (ct->kind == CFFI_K_ARRAY && ct->length < 0 && ct->item && ct->item->size > 0) ct = cffi_make_arr(ct->item, blen / ct->item->size);
    return cffi_cdata_val(cffi_cdata_new(ct, (unsigned char *)(uintptr_t)p, blen, 0, a[1]));
}

static rt_val cffi_fn_memmove(rt_val *a, int64_t n)
{
    const unsigned char *dp = NULL, *sp = NULL;
    int64_t dl = 0, sl = 0;
    if (n != 3) rt_fail("TypeError", "memmove() takes 3 arguments");
    int64_t cnt = cffi_to_i64(a[2]);
    if (cnt < 0) rt_fail("ValueError", "negative count");
    if (cffi_is_cdata(a[0])) dp = ((cffi_cdata *)rt_val_obj_ptr(a[0]))->data;
    else if (!by_flat(a[0], &dp, &dl)) rt_fail("TypeError", "memmove() dest must be cdata or a writable buffer");
    if (cffi_is_cdata(a[1])) sp = ((cffi_cdata *)rt_val_obj_ptr(a[1]))->data;
    else if (!by_flat(a[1], &sp, &sl)) rt_fail("TypeError", "memmove() src must be cdata or a buffer");
    if (cnt > 0) memmove((unsigned char *)(uintptr_t)dp, sp, (size_t)cnt);
    return rt_val_none();
}

static rt_val cffi_fn_callback(rt_val *a, int64_t n)
{
    if (n < 2 || n > 4 || !cffi_is_ctype(a[0])) rt_fail("TypeError", "callback() requires (CType, callable[, error, onerror])");
    cffi_ctype *fn_ct = cffi_fn_of((cffi_ctype *)rt_val_obj_ptr(a[0]));
    if (fn_ct->kind != CFFI_K_FUNCTION) rt_fail("TypeError", "expected a function type for callback()");
    cffi_closure_rec *rec = (cffi_closure_rec *)rt_alloc(sizeof(cffi_closure_rec));
    void *code_ptr = NULL;
    rec->fn_ct = fn_ct;
    rec->callable = a[1];
    rec->err_val = (n >= 3) ? a[2] : rt_val_none();
    rec->ret_ffi = cffi_ffi_type_for(fn_ct->result ? fn_ct->result : cffi_make_void());
    if (fn_ct->nargs > 0) {
        rec->arg_ffis = (ffi_type **)malloc((size_t)fn_ct->nargs * sizeof(ffi_type *));
        if (!rec->arg_ffis) rt_fail("MemoryError", "out of memory");
        for (int64_t i = 0; i < fn_ct->nargs; i++) rec->arg_ffis[i] = cffi_ffi_type_for(fn_ct->args[i]);
    }
    if (ffi_prep_cif(&rec->cif, FFI_DEFAULT_ABI, (unsigned)fn_ct->nargs, rec->ret_ffi, rec->arg_ffis) != FFI_OK) {
        rt_fail("RuntimeError", "ffi_prep_cif failed for CFFI callback");
    }
    rec->closure = (ffi_closure *)ffi_closure_alloc(sizeof(ffi_closure), &code_ptr);
    if (!rec->closure) rt_fail("MemoryError", "ffi_closure_alloc failed");
    rec->code_ptr = code_ptr;
    if (ffi_prep_closure_loc(rec->closure, &rec->cif, cffi_closure_trampoline, rec, code_ptr) != FFI_OK) {
        ffi_closure_free(rec->closure);
        rt_fail("RuntimeError", "ffi_prep_closure_loc failed for CFFI callback");
    }
    cffi_ensure_roots();
    rt_lock_acquire(&cffi_lock);
    if (cffi_closures_len == cffi_closures_cap) {
        size_t nc = cffi_closures_cap ? cffi_closures_cap * 2u : 16u;
        cffi_closure_rec **nt = (cffi_closure_rec **)rt_alloc(nc * sizeof(cffi_closure_rec *));
        if (cffi_closures_len > 0) memcpy(nt, cffi_closures, cffi_closures_len * sizeof(cffi_closure_rec *));
        cffi_closures = nt;
        cffi_closures_cap = nc;
    }
    cffi_closures[cffi_closures_len++] = rec;
    rt_lock_release(&cffi_lock);
    cffi_cdata *cd = cffi_cdata_new(cffi_make_ptr(fn_ct), (unsigned char *)code_ptr, 0, 0, a[1]);
    cd->closure_rec = rec;
    rt_gc_wb(&cd->closure_rec);
    return cffi_cdata_val(cd);
}

static rt_val cffi_fn_gcp(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3 || !cffi_is_cdata(a[0])) rt_fail("TypeError", "gcp() requires (cdata, destructor[, size])");
    cffi_cdata *src = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    cffi_cdata *cd = cffi_cdata_new(src->ct, src->data, src->own_size, 0, a[0]);
    cd->gc_destructor = a[1];
    rt_gc_wb_val(&cd->gc_destructor, a[1]);
    return cffi_cdata_val(cd);
}

static rt_val cffi_fn_release(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "release() takes 1 argument");
    if (cffi_is_cdata(a[0])) {
        cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
        if (!rt_val_is_none(cd->gc_destructor)) {
            rt_val d = cd->gc_destructor;
            rt_val arg = a[0];
            cd->gc_destructor = rt_val_none();
            (void)rt_val_call(d, &arg, 1);
        }
    }
    return rt_val_none();
}

/* ---------- Relocatable dynamic-library path resolution ---------- */

#ifdef PATH_MAX
#define CFFI_PATH_CAP ((size_t)PATH_MAX + 1u)
#else
#define CFFI_PATH_CAP 4096u
#endif

static int cffi_file_exists(const char *path)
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

static int cffi_get_exe_dir(char *out, size_t out_cap)
{
    if (!out || out_cap < 2u) return 0;
#if defined(__APPLE__)
    char stack_raw[CFFI_PATH_CAP];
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
    char resolved_buf[CFFI_PATH_CAP];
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
    char buf[CFFI_PATH_CAP];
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

static char *cffi_path_join(const char *dir, const char *rel)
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

static char *cffi_path_parent(const char *dir)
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
    if (!slash) return cffi_path_join(dir, "..");
    size_t plen = (slash == dir) ? 1u : (size_t)(slash - dir);
    char *out = (char *)rt_alloc_atomic(plen + 1u);
    memcpy(out, dir, plen);
    out[plen] = '\0';
    return out;
}

typedef struct cffi_str_list {
    const char **items;
    size_t len;
    size_t cap;
} cffi_str_list;

static void cffi_str_list_push(cffi_str_list *lst, const char *s)
{
    if (!s || s[0] == '\0') return;
    if (lst->len == lst->cap) {
        size_t ncap = lst->cap ? lst->cap * 2u : 8u;
        const char **nitems = (const char **)rt_alloc(ncap * sizeof(const char *));
        if (lst->len > 0u) memcpy(nitems, lst->items, lst->len * sizeof(const char *));
        lst->items = nitems;
        lst->cap = ncap;
    }
    lst->items[lst->len++] = s;
}

static void cffi_collect_search_dirs(cffi_str_list *dirs)
{
    const char *env = getenv("CANOPY_LIB_DIR");
    if (env && env[0] != '\0') {
        const char *p = env;
        while (*p != '\0') {
            const char *colon = strchr(p, ':');
            size_t len = colon ? (size_t)(colon - p) : strlen(p);
            if (len > 0u) {
                char *copy = (char *)rt_alloc_atomic(len + 1u);
                memcpy(copy, p, len);
                copy[len] = '\0';
                cffi_str_list_push(dirs, copy);
            }
            if (!colon) break;
            p = colon + 1;
        }
    }
    char exe_dir_buf[CFFI_PATH_CAP];
    if (cffi_get_exe_dir(exe_dir_buf, sizeof(exe_dir_buf))) {
        size_t elen = strlen(exe_dir_buf);
        char *exe_dir = (char *)rt_alloc_atomic(elen + 1u);
        memcpy(exe_dir, exe_dir_buf, elen + 1u);
        char *parent = cffi_path_parent(exe_dir);
        cffi_str_list_push(dirs, exe_dir);
        cffi_str_list_push(dirs, cffi_path_join(exe_dir, "lib"));
        cffi_str_list_push(dirs, cffi_path_join(parent, "lib"));
        cffi_str_list_push(dirs, cffi_path_join(parent, "Frameworks"));
    }
}

static void *cffi_dlopen_with_fallback(const char *path, int flags, const char **out_err)
{
    void *h = dlopen(path, flags);
    if (h) return h;
    const char *raw_err = dlerror();
    char *first_err = NULL;
    if (raw_err) {
        size_t elen = strlen(raw_err);
        first_err = (char *)rt_alloc_atomic(elen + 1u);
        memcpy(first_err, raw_err, elen + 1u);
    }
    if (path && path[0] != '\0' && strchr(path, '/') == NULL) {
        cffi_str_list dirs = { NULL, 0u, 0u };
        cffi_collect_search_dirs(&dirs);
        for (size_t i = 0u; i < dirs.len; i++) {
            char *cand = cffi_path_join(dirs.items[i], path);
            if (!cffi_file_exists(cand)) continue;
            h = dlopen(cand, flags);
            if (h) return h;
            const char *cand_err = dlerror();
            if (out_err) *out_err = cand_err ? cand_err : "dlopen failed";
            return NULL;
        }
    }
    if (out_err) *out_err = first_err ? first_err : "dlopen failed";
    return NULL;
}

static rt_val cffi_fn_load_library(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2) rt_fail("TypeError", "load_library() takes 1 or 2 arguments");
    int flags = (n == 2) ? (int)cffi_to_i64(a[1]) : 0;
    if ((flags & (CFFI_RTLD_LAZY | CFFI_RTLD_NOW)) == 0) flags |= CFFI_RTLD_LAZY;
    const char *path = rt_val_is_none(a[0]) ? NULL : cffi_str_cstr(a[0], "library path");
    const char *err = NULL;
    void *h = cffi_dlopen_with_fallback(path, flags, &err);
    if (!h) {
        rt_fail_fmt("OSError", "cannot load library '%s': %s", path ? path : "<None>", err ? err : "dlopen failed");
    }
    cffi_clib_obj *lib = (cffi_clib_obj *)rt_obj_new(&cffi_clib_class, sizeof(cffi_clib_obj));
    lib->handle = h;
    lib->path = path;
    return rt_val_obj(&lib->hdr);
}

static rt_val cffi_fn_getcname(rt_val *a, int64_t n)
{
    if (n != 2 || !cffi_is_ctype(a[0])) rt_fail("TypeError", "getcname() requires (CType, replace_with)");
    return sys_cstr(cffi_format_cname((cffi_ctype *)rt_val_obj_ptr(a[0]), cffi_str_cstr(a[1], "replace_with"), NULL));
}

static rt_val cffi_fn_get_errno(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_int(cffi_errno_val); }

static rt_val cffi_fn_set_errno(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "set_errno() takes 1 argument");
    cffi_errno_val = (int)cffi_to_i64(a[0]);
    return rt_val_none();
}

static rt_val cffi_fn_newp_handle(rt_val *a, int64_t n)
{
    if (n != 2 || !cffi_is_ctype(a[0])) rt_fail("TypeError", "newp_handle() requires (CType, obj)");
    cffi_handle_box *box = (cffi_handle_box *)rt_alloc(sizeof(cffi_handle_box));
    box->val = a[1];
    cffi_ensure_roots();
    rt_lock_acquire(&cffi_lock);
    if (cffi_handles_len == cffi_handles_cap) {
        size_t nc = cffi_handles_cap ? cffi_handles_cap * 2u : 16u;
        cffi_handle_box **nt = (cffi_handle_box **)rt_alloc(nc * sizeof(cffi_handle_box *));
        if (cffi_handles_len > 0) memcpy(nt, cffi_handles, cffi_handles_len * sizeof(cffi_handle_box *));
        cffi_handles = nt;
        cffi_handles_cap = nc;
    }
    cffi_handles[cffi_handles_len++] = box;
    rt_lock_release(&cffi_lock);
    return cffi_cdata_val(cffi_cdata_new((cffi_ctype *)rt_val_obj_ptr(a[0]), (unsigned char *)box, 0, 0, a[1]));
}

static rt_val cffi_fn_from_handle(rt_val *a, int64_t n)
{
    if (n != 1 || !cffi_is_cdata(a[0])) rt_fail("TypeError", "from_handle() requires a cdata pointer");
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[0]);
    if (!cd->data) rt_fail("RuntimeError", "cannot use from_handle() on NULL");
    return ((cffi_handle_box *)cd->data)->val;
}

static rt_val cffi_fn_get_types(rt_val *a, int64_t n)
{
    rt_val pair[2] = { rt_val_class(&cffi_cdata_base_class), rt_val_class(&cffi_ctype_class) };
    (void)a; (void)n;
    return rt_val_tuple(rt_tuple_from(2, pair));
}

/* ---------- `FFI` class methods (compiled API-mode `ffi` object) ---------- */

static rt_val cffi_ffi_m_new(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3) rt_fail("TypeError", "ffi.new() takes 1 or 2 arguments");
    return cffi_do_newp(cffi_resolve_type_arg((cffi_compiled_ffi *)rt_val_obj_ptr(a[0]), a[1]), (n == 3) ? a[2] : rt_val_none());
}

static rt_val cffi_ffi_m_cast(rt_val *a, int64_t n)
{
    if (n != 3) rt_fail("TypeError", "ffi.cast() takes 2 arguments");
    return cffi_do_cast(cffi_resolve_type_arg((cffi_compiled_ffi *)rt_val_obj_ptr(a[0]), a[1]), a[2]);
}

static rt_val cffi_ffi_m_typeof(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail("TypeError", "ffi.typeof() takes 1 argument");
    if (rt_val_is_str(a[1])) return rt_val_obj(&cffi_resolve_type_arg((cffi_compiled_ffi *)rt_val_obj_ptr(a[0]), a[1])->hdr);
    return cffi_fn_typeof(&a[1], 1);
}

static rt_val cffi_ffi_m_sizeof(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail("TypeError", "ffi.sizeof() takes 1 argument");
    if (rt_val_is_str(a[1])) {
        rt_val ct = rt_val_obj(&cffi_resolve_type_arg((cffi_compiled_ffi *)rt_val_obj_ptr(a[0]), a[1])->hdr);
        return cffi_fn_sizeof(&ct, 1);
    }
    return cffi_fn_sizeof(&a[1], 1);
}

static rt_val cffi_ffi_m_alignof(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail("TypeError", "ffi.alignof() takes 1 argument");
    rt_val ct = rt_val_obj(&cffi_resolve_type_arg((cffi_compiled_ffi *)rt_val_obj_ptr(a[0]), a[1])->hdr);
    return cffi_fn_alignof(&ct, 1);
}

static rt_val cffi_ffi_m_offsetof(rt_val *a, int64_t n)
{
    if (n < 3) rt_fail("TypeError", "ffi.offsetof() takes at least 2 arguments");
    cffi_ctype *ct = cffi_resolve_type_arg((cffi_compiled_ffi *)rt_val_obj_ptr(a[0]), a[1]);
    int64_t total = 0;
    for (int64_t i = 2; i < n; i++) {
        rt_val args[2] = { rt_val_obj(&ct->hdr), a[i] };
        rt_tuple *t = rt_val_tuple_ptr(cffi_fn_typeoffsetof(args, 2));
        ct = (cffi_ctype *)rt_val_obj_ptr(t->items[0]);
        total += cffi_to_i64(t->items[1]);
    }
    return rt_val_int((rt_int)total);
}

static rt_val cffi_ffi_m_addressof(rt_val *a, int64_t n)
{
    if (n < 2 || !cffi_is_cdata(a[1])) rt_fail("TypeError", "ffi.addressof() requires a cdata");
    cffi_cdata *cd = (cffi_cdata *)rt_val_obj_ptr(a[1]);
    cffi_ctype *ct = cd->ct;
    int64_t total = 0;
    for (int64_t i = 2; i < n; i++) {
        rt_val args[2] = { rt_val_obj(&ct->hdr), a[i] };
        rt_tuple *t = rt_val_tuple_ptr(cffi_fn_typeoffsetof(args, 2));
        ct = (cffi_ctype *)rt_val_obj_ptr(t->items[0]);
        total += cffi_to_i64(t->items[1]);
    }
    return cffi_cdata_val(cffi_cdata_new(cffi_make_ptr(ct), cd->data + total, 0, 0, a[1]));
}

static rt_val cffi_ffi_m_string(rt_val *a, int64_t n) { return cffi_fn_string(&a[1], n - 1); }
static rt_val cffi_ffi_m_unpack(rt_val *a, int64_t n) { return cffi_fn_unpack(&a[1], n - 1); }
static rt_val cffi_ffi_m_memmove(rt_val *a, int64_t n) { return cffi_fn_memmove(&a[1], n - 1); }
static rt_val cffi_ffi_m_gc(rt_val *a, int64_t n) { return cffi_fn_gcp(&a[1], n - 1); }
static rt_val cffi_ffi_m_release(rt_val *a, int64_t n) { return cffi_fn_release(&a[1], n - 1); }
static rt_val cffi_ffi_m_from_handle(rt_val *a, int64_t n) { return cffi_fn_from_handle(&a[1], n - 1); }

static rt_val cffi_ffi_m_buffer(rt_val *a, int64_t n)
{
    rt_val args[3];
    args[0] = rt_val_class(&cffi_buffer_class);
    for (int64_t i = 1; i < n && i < 3; i++) args[i] = a[i];
    return cffi_buf_new(args, n > 3 ? 3 : n);
}

static rt_val cffi_ffi_m_from_buffer(rt_val *a, int64_t n)
{
    cffi_compiled_ffi *cffi = (cffi_compiled_ffi *)rt_val_obj_ptr(a[0]);
    rt_val args[2];
    if (n == 2) {
        args[0] = rt_val_obj(&cffi_make_arr(cffi_make_prim(CFFI_PRIM_CHAR), -1)->hdr);
        args[1] = a[1];
    } else if (n >= 3) {
        args[0] = rt_val_obj(&cffi_resolve_type_arg(cffi, a[1])->hdr);
        args[1] = a[2];
    } else {
        rt_fail("TypeError", "ffi.from_buffer() takes 1 to 3 arguments");
    }
    return cffi_fn_from_buffer(args, 2);
}

static rt_val cffi_ffi_m_callback(rt_val *a, int64_t n)
{
    rt_val args[4];
    if (n < 3) rt_fail("TypeError", "ffi.callback() requires (cdecl, python_callable)");
    args[0] = rt_val_obj(&cffi_resolve_type_arg((cffi_compiled_ffi *)rt_val_obj_ptr(a[0]), a[1])->hdr);
    for (int64_t i = 2; i < n && i < 5; i++) args[i - 1] = a[i];
    return cffi_fn_callback(args, n - 1);
}

static rt_val cffi_ffi_m_getctype(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3) rt_fail("TypeError", "ffi.getctype() takes 1 or 2 arguments");
    cffi_ctype *ct = cffi_resolve_type_arg((cffi_compiled_ffi *)rt_val_obj_ptr(a[0]), a[1]);
    return sys_cstr(cffi_format_cname(ct, (n == 3) ? cffi_str_cstr(a[2], "replace_with") : "", NULL));
}

static rt_val cffi_ffi_m_new_handle(rt_val *a, int64_t n)
{
    rt_val args[2];
    if (n != 2) rt_fail("TypeError", "ffi.new_handle() takes 1 argument");
    args[0] = rt_val_obj(&cffi_make_ptr(cffi_make_void())->hdr);
    args[1] = a[1];
    return cffi_fn_newp_handle(args, 2);
}

static rt_val cffi_ffi_m_list_types(rt_val *a, int64_t n)
{
    cffi_compiled_ffi *cffi = (cffi_compiled_ffi *)rt_val_obj_ptr(a[0]);
    rt_list *typedefs = rt_list_new();
    rt_list *structs = rt_list_new();
    rt_list *unions = rt_list_new();
    (void)n;
    if (cffi->ctx) {
        const struct cffi_type_context_s *ctx = cffi->ctx;
        for (int i = 0; i < ctx->num_typenames; i++) rt_list_append(typedefs, sys_cstr(ctx->typenames[i].name));
        for (int i = 0; i < ctx->num_struct_unions; i++) {
            const struct cffi_struct_union_s *su = &ctx->struct_unions[i];
            if (!su->name || su->name[0] == '$') continue;
            rt_list_append((su->flags & CFFI_F_UNION) ? unions : structs, sys_cstr(su->name));
        }
    }
    rt_val res[3] = { rt_val_list(typedefs), rt_val_list(structs), rt_val_list(unions) };
    return rt_val_tuple(rt_tuple_from(3, res));
}

static rt_val cffi_ffi_m_integer_const(rt_val *a, int64_t n)
{
    cffi_compiled_ffi *cffi = (cffi_compiled_ffi *)rt_val_obj_ptr(a[0]);
    if (n != 2) rt_fail("TypeError", "ffi.integer_const() takes 1 argument");
    const char *name = cffi_str_cstr(a[1], "constant name");
    if (cffi->ctx) {
        int gi = cffi_bsearch_global(cffi->ctx, name);
        if (gi >= 0) {
            unsigned char gop = CFFI_GETOP(cffi->ctx->globals[gi].type_op);
            if (gop == CFFI_OP_CONSTANT_INT || gop == CFFI_OP_ENUM) return cffi_eval_const_int(&cffi->ctx->globals[gi]);
        }
    }
    rt_fail_fmt("ValueError", "integer constant '%s' not found", name);
}

static rt_val cffi_ffi_get_errno(rt_val *a, int64_t n) { (void)a; (void)n; return rt_val_int(cffi_errno_val); }
static rt_val cffi_ffi_set_errno(rt_val *a, int64_t n) { (void)n; cffi_errno_val = (int)cffi_to_i64(a[1]); return rt_val_none(); }

/* ---------- `_init_cffi_1_0_external_module` and `rt_cffi_load_ext` ---------- */

static rt_val cffi_fn_init_external_module(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail("TypeError", "_init_cffi_1_0_external_module() takes 1 argument");
    void **raw = (void **)(uintptr_t)cffi_to_u64(a[0]);
    if (!raw) rt_fail("ValueError", "NULL init struct pointer");
    const char *mod_name = (const char *)raw[0];
    void **exports = (void **)raw[2];
    const struct cffi_type_context_s *ctx = (const struct cffi_type_context_s *)raw[3];
    cffi_fill_exports(exports);
    cffi_compiled_ffi *cffi = (cffi_compiled_ffi *)rt_obj_new(&cffi_ffi_class, sizeof(cffi_compiled_ffi));
    cffi->ctx = ctx;
    cffi->mod_name = mod_name ? cffi_strdup(mod_name) : "";
    cffi->num_types = ctx->num_types;
    cffi->types = (ctx->num_types > 0) ? (cffi_ctype **)rt_alloc((size_t)ctx->num_types * sizeof(cffi_ctype *)) : NULL;
    cffi->type_cache = rt_dict_new();
    /* Resolve every ctx->types[i] and patch it with its cffi_ctype*, so the .so's `_cffi_type(index)` works. */
    for (int i = 0; i < ctx->num_types; i++) {
        cffi_opcode_t op = ctx->types[i];
        if ((((uintptr_t)op) & 1u) == 0u) continue;
        unsigned char code = CFFI_GETOP(op);
        if (code == CFFI_OP_FUNCTION_END || code == CFFI_OP_BITFIELD || code == CFFI_OP_TYPENAME) continue;
        (void)cffi_resolve_ctx_type(cffi, i);
        if (code == CFFI_OP_ARRAY) i++;
    }
    for (int i = 0; i < ctx->num_types; i++) {
        if (cffi->types[i] && (((uintptr_t)ctx->types[i]) & 1u) != 0u && CFFI_GETOP(ctx->types[i]) != CFFI_OP_FUNCTION_END) {
            ctx->types[i] = (cffi_opcode_t)cffi->types[i];
        }
    }
    cffi_lib_obj *lib = (cffi_lib_obj *)rt_obj_new(&cffi_lib_class, sizeof(cffi_lib_obj));
    lib->cffi = cffi;
    lib->cache = rt_dict_new();
    rt_str mname_s = { cffi->mod_name, (int64_t)strlen(cffi->mod_name) };
    rt_val mod = rt_mod_new(mname_s);
    nm_set(rt_val_obj_ptr(mod), "ffi", rt_val_obj(&cffi->hdr));
    nm_set(rt_val_obj_ptr(mod), "lib", rt_val_obj(&lib->hdr));
    return mod;
}

static void cffi_buf_append(char *buf, size_t cap, size_t *pos, const char *s)
{
    if (!s || *pos + 1u >= cap) return;
    size_t slen = strlen(s);
    size_t avail = cap - *pos - 1u;
    if (slen > avail) slen = avail;
    memcpy(buf + *pos, s, slen);
    *pos += slen;
    buf[*pos] = '\0';
}

rt_val rt_cffi_load_ext(rt_str mod_name, rt_str so_path, rt_str init_sym)
{
    cffi_init_classes();
    char *mod_c = (char *)rt_alloc_atomic((size_t)mod_name.len + 1u);
    char *path_c = (char *)rt_alloc_atomic((size_t)so_path.len + 1u);
    char *sym_c = (char *)rt_alloc_atomic((size_t)init_sym.len + 1u);
    memcpy(mod_c, mod_name.p, (size_t)mod_name.len);
    mod_c[mod_name.len] = '\0';
    memcpy(path_c, so_path.p, (size_t)so_path.len);
    path_c[so_path.len] = '\0';
    memcpy(sym_c, init_sym.p, (size_t)init_sym.len);
    sym_c[init_sym.len] = '\0';

    const char *last_slash = strrchr(path_c, '/');
    const char *basename = last_slash ? (last_slash + 1) : path_c;
    const char *last_dot = strrchr(mod_c, '.');
    const char *leaf = last_dot ? (last_dot + 1) : mod_c;

    const char *cands[4];
    size_t ncands = 0u;
    if (last_dot && last_dot > mod_c && basename[0] != '\0') {
        size_t pkg_len = (size_t)(last_dot - mod_c);
        size_t blen = strlen(basename);
        char *pkg_rel = (char *)rt_alloc_atomic(pkg_len + 1u + blen + 1u);
        for (size_t i = 0u; i < pkg_len; i++) {
            pkg_rel[i] = (mod_c[i] == '.') ? '/' : mod_c[i];
        }
        pkg_rel[pkg_len] = '/';
        memcpy(pkg_rel + pkg_len + 1u, basename, blen + 1u);
        cands[ncands++] = pkg_rel;
    }
    if (basename[0] != '\0') {
        cands[ncands++] = basename;
    }
    {
        size_t llen = strlen(leaf);
        char *leaf_so = (char *)rt_alloc_atomic(llen + 4u);
        memcpy(leaf_so, leaf, llen);
        memcpy(leaf_so + llen, ".so", 4u);
        if (strcmp(leaf_so, basename) != 0) {
            cands[ncands++] = leaf_so;
        }
#if defined(__APPLE__)
        char *leaf_dylib = (char *)rt_alloc_atomic(llen + 7u);
        memcpy(leaf_dylib, leaf, llen);
        memcpy(leaf_dylib + llen, ".dylib", 7u);
        if (strcmp(leaf_dylib, basename) != 0) {
            cands[ncands++] = leaf_dylib;
        }
#endif
    }

    cffi_str_list dirs = { NULL, 0u, 0u };
    cffi_collect_search_dirs(&dirs);

    void *h = NULL;
    const char *resolved_path = NULL;
    for (size_t di = 0u; di < dirs.len && !h; di++) {
        for (size_t ci = 0u; ci < ncands; ci++) {
            char *cand = cffi_path_join(dirs.items[di], cands[ci]);
            if (!cffi_file_exists(cand)) continue;
            h = dlopen(cand, RTLD_NOW | RTLD_LOCAL);
            if (!h) {
                const char *err = dlerror();
                rt_fail_fmt("ImportError", "cannot load CFFI extension '%s' from '%s': %s", mod_c, cand, err ? err : "dlopen failed");
            }
            resolved_path = cand;
            break;
        }
    }
    if (!h && path_c[0] != '\0' && cffi_file_exists(path_c)) {
        h = dlopen(path_c, RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            const char *err = dlerror();
            rt_fail_fmt("ImportError", "cannot load CFFI extension '%s' from '%s': %s", mod_c, path_c, err ? err : "dlopen failed");
        }
        resolved_path = path_c;
    }
    if (!h) {
        const char *expected = (basename[0] != '\0') ? basename : ((ncands > 0u) ? cands[0] : mod_c);
        size_t total = 128u + strlen(mod_c) + strlen(expected) + strlen(path_c);
        for (size_t di = 0u; di < dirs.len; di++) total += strlen(dirs.items[di]) + 4u;
        char *msg = (char *)rt_alloc_atomic(total);
        msg[0] = '\0';
        size_t pos = 0u;
        cffi_buf_append(msg, total, &pos, "cannot find CFFI extension '");
        cffi_buf_append(msg, total, &pos, mod_c);
        cffi_buf_append(msg, total, &pos, "' (expected '");
        cffi_buf_append(msg, total, &pos, expected);
        cffi_buf_append(msg, total, &pos, "'); searched: ");
        for (size_t di = 0u; di < dirs.len; di++) {
            if (di > 0u) cffi_buf_append(msg, total, &pos, ", ");
            cffi_buf_append(msg, total, &pos, "'");
            cffi_buf_append(msg, total, &pos, dirs.items[di]);
            cffi_buf_append(msg, total, &pos, "'");
        }
        if (path_c[0] != '\0') {
            if (dirs.len > 0u) cffi_buf_append(msg, total, &pos, ", ");
            cffi_buf_append(msg, total, &pos, "build-time '");
            cffi_buf_append(msg, total, &pos, path_c);
            cffi_buf_append(msg, total, &pos, "'");
        }
        rt_fail("ImportError", msg);
    }
    void *sym = dlsym(h, sym_c);
    if (!sym) {
        const char *err = dlerror();
        rt_fail_fmt("ImportError", "CFFI extension '%s' does not export '%s': %s", resolved_path, sym_c, err ? err : "dlsym failed");
    }
    rt_cffi_shim_clear_err();
    cffi_pyobj_shim *(*init_fn)(void) = NULL;
    memcpy(&init_fn, &sym, sizeof init_fn);
    cffi_pyobj_shim *res = init_fn();
    if (!res || rt_cffi_shim_has_err()) {
        cffi_shim_decref(res);
        cffi_shim_rethrow();
        rt_fail_fmt("ImportError", "initialization of CFFI extension '%s' failed", mod_c);
    }
    rt_val mod = cffi_shim_unbox(res);
    cffi_shim_decref(res);
    if (rt_val_is_obj(mod)) {
        rt_str fstr = { resolved_path, (int64_t)strlen(resolved_path) };
        nm_set(rt_val_obj_ptr(mod), "__file__", rt_val_str(fstr));
    }
    {
        rt_dict *mods = rt_sys_modules();
        if (mods) rt_dict_set(mods, rt_val_str(mod_name), mod);
    }
    return mod;
}

static rt_val cffi_fn_load_ext(rt_val *a, int64_t n)
{
    if (n != 3) rt_fail("TypeError", "_load_ext() takes 3 arguments");
    const char *m = cffi_str_cstr(a[0], "module name");
    const char *p = cffi_str_cstr(a[1], "extension path");
    const char *s = cffi_str_cstr(a[2], "init symbol");
    rt_str ms = { m, (int64_t)strlen(m) };
    rt_str ps = { p, (int64_t)strlen(p) };
    rt_str ss = { s, (int64_t)strlen(s) };
    return rt_cffi_load_ext(ms, ps, ss);
}

/* ---------- Class & module registration ---------- */

static const char *const cffi_var_self_pnames[] = { "self" };
static const rt_sig cffi_var_self_sig = { .nposonly = 1, .nkwonly = 0, .varargs = 1, .varkw = 1 };

SYS_FUNC(cf_ctype_repr, cffi_ctype_repr, "CType.__repr__");
SYS_FUNC(cf_ctype_kind, cffi_ctype_kind, "CType.kind");
SYS_FUNC(cf_ctype_cname, cffi_ctype_cname, "CType.cname");
SYS_FUNC(cf_ctype_item, cffi_ctype_item, "CType.item");
SYS_FUNC(cf_ctype_length, cffi_ctype_length, "CType.length");
SYS_FUNC(cf_ctype_fields, cffi_ctype_fields, "CType.fields");
SYS_FUNC(cf_ctype_args, cffi_ctype_args, "CType.args");
SYS_FUNC(cf_ctype_result, cffi_ctype_result, "CType.result");
SYS_FUNC(cf_ctype_ellipsis, cffi_ctype_ellipsis, "CType.ellipsis");
SYS_FUNC(cf_ctype_abi, cffi_ctype_abi, "CType.abi");
SYS_FUNC(cf_ctype_elements, cffi_ctype_elements, "CType.elements");
SYS_FUNC(cf_ctype_relements, cffi_ctype_relements, "CType.relements");

static rt_slot cffi_ctype_slots[] = { IOS("__repr__", cf_ctype_repr) };
static rt_class cffi_ctype_class = { .name = "CType", .slots = cffi_ctype_slots, .nslots = 1, .size = sizeof(cffi_ctype), .ready = RT_CLS_GC_EXACT | RT_CLS_GC_VALS(1) | RT_CLS_GC_PTRS(8) };

SYS_FUNC(cf_cfield_type, cffi_cfield_type, "CField.type");
SYS_FUNC(cf_cfield_offset, cffi_cfield_offset, "CField.offset");
SYS_FUNC(cf_cfield_bitshift, cffi_cfield_bitshift, "CField.bitshift");
SYS_FUNC(cf_cfield_bitsize, cffi_cfield_bitsize, "CField.bitsize");
static rt_class cffi_cfield_class = { .name = "CField", .size = sizeof(cffi_cfield), .ready = RT_CLS_GC_EXACT | RT_CLS_GC_PTRS(2) };

SYS_FUNC(cf_cdata_repr, cffi_cdata_repr, "_CDataBase.__repr__");
SYS_FUNC(cf_cdata_getattr, cffi_cdata_getattr, "_CDataBase.__getattr__");
SYS_FUNC(cf_cdata_setattr, cffi_cdata_setattr, "_CDataBase.__setattr__");
SYS_FUNC(cf_cdata_getitem, cffi_cdata_getitem, "_CDataBase.__getitem__");
SYS_FUNC(cf_cdata_setitem, cffi_cdata_setitem, "_CDataBase.__setitem__");
SYS_FUNC(cf_cdata_len, cffi_cdata_len, "_CDataBase.__len__");
SYS_FUNC(cf_cdata_bool, cffi_cdata_bool, "_CDataBase.__bool__");
SYS_FUNC(cf_cdata_int, cffi_cdata_int, "_CDataBase.__int__");
SYS_FUNC(cf_cdata_float, cffi_cdata_float, "_CDataBase.__float__");
SYS_FUNC(cf_cdata_add, cffi_cdata_add, "_CDataBase.__add__");
SYS_FUNC(cf_cdata_sub, cffi_cdata_sub, "_CDataBase.__sub__");
SYS_FUNC(cf_cdata_eq, cffi_cdata_eq, "_CDataBase.__eq__");
SYS_FUNC(cf_cdata_ne, cffi_cdata_ne, "_CDataBase.__ne__");
SYS_FUNC(cf_cdata_hash, cffi_cdata_hash, "_CDataBase.__hash__");
SYS_FUNC(cf_cdata_iter, cffi_cdata_iter_fn, "_CDataBase.__iter__");
static rt_func cf_cdata_call = {
    .fn = cffi_cdata_call, .name = "_CDataBase.__call__", .nparams = 1, .ndefaults = 0, .defaults = NULL,
    .pnames = cffi_var_self_pnames, .sig = &cffi_var_self_sig
};

static rt_slot cffi_cdata_slots[] = {
    IOS("__repr__", cf_cdata_repr), IOS("__str__", cf_cdata_repr),
    IOS("__getattr__", cf_cdata_getattr), IOS("__setattr__", cf_cdata_setattr),
    IOS("__getitem__", cf_cdata_getitem), IOS("__setitem__", cf_cdata_setitem),
    IOS("__len__", cf_cdata_len), IOS("__bool__", cf_cdata_bool),
    IOS("__int__", cf_cdata_int), IOS("__index__", cf_cdata_int), IOS("__float__", cf_cdata_float),
    IOS("__add__", cf_cdata_add), IOS("__sub__", cf_cdata_sub),
    IOS("__eq__", cf_cdata_eq), IOS("__ne__", cf_cdata_ne), IOS("__hash__", cf_cdata_hash),
    IOS("__call__", cf_cdata_call), IOS("__iter__", cf_cdata_iter),
};
static rt_class cffi_cdata_base_class = {
    .name = "_CDataBase", .slots = cffi_cdata_slots,
    .nslots = (int32_t)(sizeof cffi_cdata_slots / sizeof cffi_cdata_slots[0]), .size = sizeof(cffi_cdata),
    .ready = RT_CLS_GC_EXACT | RT_CLS_GC_VALS(2) | RT_CLS_GC_PTRS(3),
};
static rt_class *cffi_cdata_own_bases[1] = { &cffi_cdata_base_class };
static rt_class cffi_cdata_own_class = { .name = "__CDataOwn", .size = sizeof(cffi_cdata), .ready = RT_CLS_GC_EXACT | RT_CLS_GC_VALS(2) | RT_CLS_GC_PTRS(3), .bases = cffi_cdata_own_bases, .nbases = 1 };

SYS_FUNC(cf_buf_new, cffi_buf_new, "buffer.__new__");
SYS_FUNC(cf_buf_len, cffi_buf_len, "buffer.__len__");
SYS_FUNC(cf_buf_getitem, cffi_buf_getitem, "buffer.__getitem__");
SYS_FUNC(cf_buf_setitem, cffi_buf_setitem, "buffer.__setitem__");
static rt_slot cffi_buf_slots[] = {
    IOS("__new__", cf_buf_new), IOS("__len__", cf_buf_len), IOS("__getitem__", cf_buf_getitem), IOS("__setitem__", cf_buf_setitem),
};
static rt_class cffi_buffer_class = { .name = "buffer", .slots = cffi_buf_slots, .nslots = 4, .size = sizeof(cffi_buffer_obj), .ready = RT_CLS_GC_EXACT | RT_CLS_GC_VALS(1) | RT_CLS_GC_PTRS(1) };

SYS_FUNC(cf_clib_load_fn, cffi_clib_load_function, "CLibrary.load_function");
SYS_FUNC(cf_clib_read_var, cffi_clib_read_variable, "CLibrary.read_variable");
SYS_FUNC(cf_clib_write_var, cffi_clib_write_variable, "CLibrary.write_variable");
SYS_FUNC(cf_clib_close, cffi_clib_close, "CLibrary.close_lib");
static rt_slot cffi_clib_slots[] = {
    IOS("load_function", cf_clib_load_fn), IOS("read_variable", cf_clib_read_var),
    IOS("write_variable", cf_clib_write_var), IOS("close_lib", cf_clib_close),
};
static rt_class cffi_clib_class = { .name = "CLibrary", .slots = cffi_clib_slots, .nslots = 4, .size = sizeof(cffi_clib_obj) };

static rt_func cf_bltn_call = {
    .fn = cffi_bltn_call, .name = "__FFIFunctionWrapper.__call__", .nparams = 1, .ndefaults = 0, .defaults = NULL,
    .pnames = cffi_var_self_pnames, .sig = &cffi_var_self_sig
};
SYS_FUNC(cf_bltn_repr, cffi_bltn_repr, "__FFIFunctionWrapper.__repr__");
static rt_slot cffi_bltn_slots[] = { IOS("__call__", cf_bltn_call), IOS("__repr__", cf_bltn_repr) };
static rt_class cffi_bltn_fn_class = { .name = "__FFIFunctionWrapper", .slots = cffi_bltn_slots, .nslots = 2, .size = sizeof(cffi_bltn_fn_obj), .ready = RT_CLS_GC_EXACT | RT_CLS_GC_PTRS(2) };

SYS_FUNC(cf_lib_getattr, cffi_lib_getattr, "Lib.__getattr__");
SYS_FUNC(cf_lib_setattr, cffi_lib_setattr, "Lib.__setattr__");
SYS_FUNC(cf_lib_dir, cffi_lib_dir, "Lib.__dir__");
static rt_slot cffi_lib_slots[] = { IOS("__getattr__", cf_lib_getattr), IOS("__setattr__", cf_lib_setattr), IOS("__dir__", cf_lib_dir) };
static rt_class cffi_lib_class = { .name = "Lib", .slots = cffi_lib_slots, .nslots = 3, .size = sizeof(cffi_lib_obj) };

SYS_FUNC(cf_ffi_new, cffi_ffi_m_new, "FFI.new");
SYS_FUNC(cf_ffi_cast, cffi_ffi_m_cast, "FFI.cast");
SYS_FUNC(cf_ffi_typeof, cffi_ffi_m_typeof, "FFI.typeof");
SYS_FUNC(cf_ffi_sizeof, cffi_ffi_m_sizeof, "FFI.sizeof");
SYS_FUNC(cf_ffi_alignof, cffi_ffi_m_alignof, "FFI.alignof");
SYS_FUNC(cf_ffi_offsetof, cffi_ffi_m_offsetof, "FFI.offsetof");
SYS_FUNC(cf_ffi_addressof, cffi_ffi_m_addressof, "FFI.addressof");
SYS_FUNC(cf_ffi_string, cffi_ffi_m_string, "FFI.string");
SYS_FUNC(cf_ffi_unpack, cffi_ffi_m_unpack, "FFI.unpack");
SYS_FUNC(cf_ffi_buffer, cffi_ffi_m_buffer, "FFI.buffer");
SYS_FUNC(cf_ffi_from_buffer, cffi_ffi_m_from_buffer, "FFI.from_buffer");
SYS_FUNC(cf_ffi_memmove, cffi_ffi_m_memmove, "FFI.memmove");
SYS_FUNC(cf_ffi_gc, cffi_ffi_m_gc, "FFI.gc");
SYS_FUNC(cf_ffi_release, cffi_ffi_m_release, "FFI.release");
SYS_FUNC(cf_ffi_callback, cffi_ffi_m_callback, "FFI.callback");
SYS_FUNC(cf_ffi_getctype, cffi_ffi_m_getctype, "FFI.getctype");
SYS_FUNC(cf_ffi_new_handle, cffi_ffi_m_new_handle, "FFI.new_handle");
SYS_FUNC(cf_ffi_from_handle, cffi_ffi_m_from_handle, "FFI.from_handle");
SYS_FUNC(cf_ffi_list_types, cffi_ffi_m_list_types, "FFI.list_types");
SYS_FUNC(cf_ffi_integer_const, cffi_ffi_m_integer_const, "FFI.integer_const");
SYS_FUNC(cf_ffi_get_errno, cffi_ffi_get_errno, "FFI.errno");
SYS_FUNC(cf_ffi_set_errno, cffi_ffi_set_errno, "FFI.errno");

static rt_slot cffi_ffi_slots[] = {
    IOS("new", cf_ffi_new), IOS("cast", cf_ffi_cast), IOS("typeof", cf_ffi_typeof), IOS("sizeof", cf_ffi_sizeof),
    IOS("alignof", cf_ffi_alignof), IOS("offsetof", cf_ffi_offsetof), IOS("addressof", cf_ffi_addressof),
    IOS("string", cf_ffi_string), IOS("unpack", cf_ffi_unpack), IOS("buffer", cf_ffi_buffer),
    IOS("from_buffer", cf_ffi_from_buffer), IOS("memmove", cf_ffi_memmove), IOS("gc", cf_ffi_gc),
    IOS("release", cf_ffi_release), IOS("callback", cf_ffi_callback), IOS("getctype", cf_ffi_getctype),
    IOS("new_handle", cf_ffi_new_handle), IOS("from_handle", cf_ffi_from_handle),
    IOS("list_types", cf_ffi_list_types), IOS("integer_const", cf_ffi_integer_const),
};
static rt_class cffi_ffi_class = {
    .name = "FFI", .slots = cffi_ffi_slots,
    .nslots = (int32_t)(sizeof cffi_ffi_slots / sizeof cffi_ffi_slots[0]), .size = sizeof(cffi_compiled_ffi),
};

static rt_class *cffi_err_bases[1] = { &rt_exc_Exception };
static rt_class cffi_error_class = { .name = "error", .size = sizeof(struct rt_exc), .bases = cffi_err_bases, .nbases = 1 };

#define CFFI_MODFN(var, impl, nm) static rt_func var = { .fn = impl, .name = nm, .nparams = -1, .has_env = RT_FUNC_NOBIND }
CFFI_MODFN(cff_mod_new_void, cffi_fn_new_void_type, "new_void_type");
CFFI_MODFN(cff_mod_new_prim, cffi_fn_new_primitive_type, "new_primitive_type");
CFFI_MODFN(cff_mod_new_ptr, cffi_fn_new_pointer_type, "new_pointer_type");
CFFI_MODFN(cff_mod_new_arr, cffi_fn_new_array_type, "new_array_type");
CFFI_MODFN(cff_mod_new_struct, cffi_fn_new_struct_type, "new_struct_type");
CFFI_MODFN(cff_mod_new_union, cffi_fn_new_union_type, "new_union_type");
CFFI_MODFN(cff_mod_complete, cffi_fn_complete_struct_or_union, "complete_struct_or_union");
CFFI_MODFN(cff_mod_new_enum, cffi_fn_new_enum_type, "new_enum_type");
CFFI_MODFN(cff_mod_new_func, cffi_fn_new_function_type, "new_function_type");
CFFI_MODFN(cff_mod_newp, cffi_fn_newp, "newp");
CFFI_MODFN(cff_mod_cast, cffi_fn_cast, "cast");
CFFI_MODFN(cff_mod_typeof, cffi_fn_typeof, "typeof");
CFFI_MODFN(cff_mod_sizeof, cffi_fn_sizeof, "sizeof");
CFFI_MODFN(cff_mod_alignof, cffi_fn_alignof, "alignof");
CFFI_MODFN(cff_mod_typeoffsetof, cffi_fn_typeoffsetof, "typeoffsetof");
CFFI_MODFN(cff_mod_rawaddressof, cffi_fn_rawaddressof, "rawaddressof");
CFFI_MODFN(cff_mod_string, cffi_fn_string, "string");
CFFI_MODFN(cff_mod_unpack, cffi_fn_unpack, "unpack");
CFFI_MODFN(cff_mod_from_buffer, cffi_fn_from_buffer, "from_buffer");
CFFI_MODFN(cff_mod_memmove, cffi_fn_memmove, "memmove");
CFFI_MODFN(cff_mod_callback, cffi_fn_callback, "callback");
CFFI_MODFN(cff_mod_gcp, cffi_fn_gcp, "gcp");
CFFI_MODFN(cff_mod_release, cffi_fn_release, "release");
CFFI_MODFN(cff_mod_load_lib, cffi_fn_load_library, "load_library");
CFFI_MODFN(cff_mod_getcname, cffi_fn_getcname, "getcname");
CFFI_MODFN(cff_mod_get_errno, cffi_fn_get_errno, "get_errno");
CFFI_MODFN(cff_mod_set_errno, cffi_fn_set_errno, "set_errno");
CFFI_MODFN(cff_mod_newp_handle, cffi_fn_newp_handle, "newp_handle");
CFFI_MODFN(cff_mod_from_handle, cffi_fn_from_handle, "from_handle");
CFFI_MODFN(cff_mod_get_types, cffi_fn_get_types, "_get_types");
CFFI_MODFN(cff_mod_init_ext, cffi_fn_init_external_module, "_init_cffi_1_0_external_module");
CFFI_MODFN(cff_mod_load_ext, cffi_fn_load_ext, "_load_ext");

static void cffi_set_prop(rt_class *cls, const char *name, rt_func *getter, rt_func *setter)
{
    rt_val args[2];
    int na = 1;
    args[0] = sys_func_val(getter);
    if (setter) { args[1] = sys_func_val(setter); na = 2; }
    rt_val prop = rt_val_call(rt_val_class(&rt_type_property), args, na);
    ntab_put((ntab **)&cls->extra, rt_name_c(name), prop);
    rt_mro_cache_invalidate();
}

static void cffi_set_module_attr(rt_class *cls)
{
    ntab_put((ntab **)&cls->extra, rt_name_c("__module__"), sys_cstr("_cffi_backend"));
}

static void cffi_init_classes(void)
{
    if (cffi_classes_ready) return;
    cffi_classes_ready = 1;
    cffi_ensure_roots();
    rt_cls_enable();
#ifndef CANOPY_WITH_PYBRIDGE
    rt_cffi_shim_anchor();
#endif
    cffi_prev_buf_hook = rt_ctypes_get_buf;
    rt_ctypes_get_buf = cffi_buf_hook_impl;
    rt_class_init(&cffi_ctype_class);
    rt_class_init(&cffi_cfield_class);
    rt_class_init(&cffi_cdata_base_class);
    rt_class_init(&cffi_cdata_own_class);
    rt_class_init(&cffi_buffer_class);
    rt_class_init(&cffi_clib_class);
    rt_class_init(&cffi_bltn_fn_class);
    rt_class_init(&cffi_lib_class);
    rt_class_init(&cffi_ffi_class);
    rt_class_init(&cffi_error_class);
    cffi_set_prop(&cffi_ctype_class, "kind", &cf_ctype_kind, NULL);
    cffi_set_prop(&cffi_ctype_class, "cname", &cf_ctype_cname, NULL);
    cffi_set_prop(&cffi_ctype_class, "item", &cf_ctype_item, NULL);
    cffi_set_prop(&cffi_ctype_class, "length", &cf_ctype_length, NULL);
    cffi_set_prop(&cffi_ctype_class, "fields", &cf_ctype_fields, NULL);
    cffi_set_prop(&cffi_ctype_class, "args", &cf_ctype_args, NULL);
    cffi_set_prop(&cffi_ctype_class, "result", &cf_ctype_result, NULL);
    cffi_set_prop(&cffi_ctype_class, "ellipsis", &cf_ctype_ellipsis, NULL);
    cffi_set_prop(&cffi_ctype_class, "abi", &cf_ctype_abi, NULL);
    cffi_set_prop(&cffi_ctype_class, "elements", &cf_ctype_elements, NULL);
    cffi_set_prop(&cffi_ctype_class, "relements", &cf_ctype_relements, NULL);
    cffi_set_prop(&cffi_cfield_class, "type", &cf_cfield_type, NULL);
    cffi_set_prop(&cffi_cfield_class, "offset", &cf_cfield_offset, NULL);
    cffi_set_prop(&cffi_cfield_class, "bitshift", &cf_cfield_bitshift, NULL);
    cffi_set_prop(&cffi_cfield_class, "bitsize", &cf_cfield_bitsize, NULL);
    cffi_set_prop(&cffi_ffi_class, "errno", &cf_ffi_get_errno, &cf_ffi_set_errno);
    cffi_cdata *null_cd = cffi_cdata_new(cffi_make_ptr(cffi_make_void()), NULL, 0, 0, rt_val_none());
    cffi_null_val = cffi_cdata_val(null_cd);
    ntab_put((ntab **)&cffi_ffi_class.extra, rt_name_c("NULL"), cffi_null_val);
    ntab_put((ntab **)&cffi_ffi_class.extra, rt_name_c("CData"), rt_val_class(&cffi_cdata_base_class));
    ntab_put((ntab **)&cffi_ffi_class.extra, rt_name_c("CType"), rt_val_class(&cffi_ctype_class));
    ntab_put((ntab **)&cffi_ffi_class.extra, rt_name_c("buffer"), rt_val_class(&cffi_buffer_class));
    ntab_put((ntab **)&cffi_ffi_class.extra, rt_name_c("error"), rt_val_class(&cffi_error_class));
    ntab_put((ntab **)&cffi_ffi_class.extra, rt_name_c("RTLD_LAZY"), rt_val_int(CFFI_RTLD_LAZY));
    ntab_put((ntab **)&cffi_ffi_class.extra, rt_name_c("RTLD_NOW"), rt_val_int(CFFI_RTLD_NOW));
    ntab_put((ntab **)&cffi_ffi_class.extra, rt_name_c("RTLD_LOCAL"), rt_val_int(CFFI_RTLD_LOCAL));
    ntab_put((ntab **)&cffi_ffi_class.extra, rt_name_c("RTLD_GLOBAL"), rt_val_int(CFFI_RTLD_GLOBAL));
    rt_mro_cache_invalidate();
    /* __module__ = "_cffi_backend" so that str(type(obj)) matches CPython (pyray inspects it). */
    cffi_set_module_attr(&cffi_ctype_class);
    cffi_set_module_attr(&cffi_cfield_class);
    cffi_set_module_attr(&cffi_cdata_base_class);
    cffi_set_module_attr(&cffi_cdata_own_class);
    cffi_set_module_attr(&cffi_buffer_class);
    cffi_set_module_attr(&cffi_clib_class);
    cffi_set_module_attr(&cffi_bltn_fn_class);
    cffi_set_module_attr(&cffi_lib_class);
    cffi_set_module_attr(&cffi_ffi_class);
    cffi_set_module_attr(&cffi_error_class);
}

static void nm_build__cffi_backend(rt_obj *m)
{
    rt_val ver = sys_cstr("2.1.1");
    rt_val cffi_mod;
    cffi_init_classes();
    if (rt_dict_lookup(rt_sys_modules(), sys_cstr("cffi"), &cffi_mod)) {
        rt_val cv = rt_val_getattr_default(cffi_mod, rt_name_c("__version__"), rt_val_dummy());
        if (rt_val_is_str(cv)) ver = cv;
    }
    nm_set(m, "__version__", ver);
    nm_set(m, "CType", rt_val_class(&cffi_ctype_class));
    nm_set(m, "CField", rt_val_class(&cffi_cfield_class));
    nm_set(m, "_CDataBase", rt_val_class(&cffi_cdata_base_class));
    nm_set(m, "__CDataOwn", rt_val_class(&cffi_cdata_own_class));
    nm_set(m, "buffer", rt_val_class(&cffi_buffer_class));
    nm_set(m, "CLibrary", rt_val_class(&cffi_clib_class));
    nm_set(m, "__FFIFunctionWrapper", rt_val_class(&cffi_bltn_fn_class));
    nm_set(m, "Lib", rt_val_class(&cffi_lib_class));
    nm_set(m, "FFI", rt_val_class(&cffi_ffi_class));
    nm_set(m, "error", rt_val_class(&cffi_error_class));
    nm_set(m, "FFI_DEFAULT_ABI", rt_val_int(CFFI_ABI_DEFAULT));
    nm_set(m, "FFI_CDECL", rt_val_int(CFFI_ABI_DEFAULT));
    nm_set(m, "RTLD_LAZY", rt_val_int(CFFI_RTLD_LAZY));
    nm_set(m, "RTLD_NOW", rt_val_int(CFFI_RTLD_NOW));
    nm_set(m, "RTLD_LOCAL", rt_val_int(CFFI_RTLD_LOCAL));
    nm_set(m, "RTLD_GLOBAL", rt_val_int(CFFI_RTLD_GLOBAL));
    nm_set(m, "new_void_type", sys_func_val(&cff_mod_new_void));
    nm_set(m, "new_primitive_type", sys_func_val(&cff_mod_new_prim));
    nm_set(m, "new_pointer_type", sys_func_val(&cff_mod_new_ptr));
    nm_set(m, "new_array_type", sys_func_val(&cff_mod_new_arr));
    nm_set(m, "new_struct_type", sys_func_val(&cff_mod_new_struct));
    nm_set(m, "new_union_type", sys_func_val(&cff_mod_new_union));
    nm_set(m, "complete_struct_or_union", sys_func_val(&cff_mod_complete));
    nm_set(m, "new_enum_type", sys_func_val(&cff_mod_new_enum));
    nm_set(m, "new_function_type", sys_func_val(&cff_mod_new_func));
    nm_set(m, "newp", sys_func_val(&cff_mod_newp));
    nm_set(m, "cast", sys_func_val(&cff_mod_cast));
    nm_set(m, "typeof", sys_func_val(&cff_mod_typeof));
    nm_set(m, "sizeof", sys_func_val(&cff_mod_sizeof));
    nm_set(m, "alignof", sys_func_val(&cff_mod_alignof));
    nm_set(m, "typeoffsetof", sys_func_val(&cff_mod_typeoffsetof));
    nm_set(m, "rawaddressof", sys_func_val(&cff_mod_rawaddressof));
    nm_set(m, "string", sys_func_val(&cff_mod_string));
    nm_set(m, "unpack", sys_func_val(&cff_mod_unpack));
    nm_set(m, "from_buffer", sys_func_val(&cff_mod_from_buffer));
    nm_set(m, "memmove", sys_func_val(&cff_mod_memmove));
    nm_set(m, "callback", sys_func_val(&cff_mod_callback));
    nm_set(m, "gcp", sys_func_val(&cff_mod_gcp));
    nm_set(m, "release", sys_func_val(&cff_mod_release));
    nm_set(m, "load_library", sys_func_val(&cff_mod_load_lib));
    nm_set(m, "getcname", sys_func_val(&cff_mod_getcname));
    nm_set(m, "get_errno", sys_func_val(&cff_mod_get_errno));
    nm_set(m, "set_errno", sys_func_val(&cff_mod_set_errno));
    nm_set(m, "newp_handle", sys_func_val(&cff_mod_newp_handle));
    nm_set(m, "from_handle", sys_func_val(&cff_mod_from_handle));
    nm_set(m, "_get_types", sys_func_val(&cff_mod_get_types));
    nm_set(m, "_init_cffi_1_0_external_module", sys_func_val(&cff_mod_init_ext));
    nm_set(m, "_load_ext", sys_func_val(&cff_mod_load_ext));
}

void rt_reg_mod__cffi_backend(void)
{
    rt_native_register("_cffi_backend", nm_build__cffi_backend);
}
