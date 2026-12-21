/* canopy runtime internal header: shared across standalone per-subsystem C11 translation units.
 * Plain ISO C11 only: zero compiler extensions, warning-free under -std=c11 -pedantic-errors -Wall -Wextra -Werror. */
#ifndef RT_INTERNAL_H
#define RT_INTERNAL_H

#include "rt.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__unix__) || defined(__APPLE__)
#include <pthread.h>
#endif

/* ---------- shared internal structs & macros ---------- */

#define RT_MAX_ELEMS (INT64_MAX / 64)
#define BY_ISINT(v) (rt_val_is_int((v)) ||rt_val_is_bool((v)))
#define SYS_FUNC(var, cfn, qual) static rt_func var = { .fn = cfn, .name = qual, .nparams = -1 }
#define IOS(label, fobj) RT_SLOT_FN(label, fobj)
#define IS_NUM(v) (rt_val_tag((v)) <= RT_T_BOOL ||rt_val_is_big((v)))
#define IS_INTLIKE(v) (rt_val_is_int((v)) ||rt_val_is_bool((v)) ||rt_val_is_big((v)))

#ifndef RT_CODEC_TABLES_H
enum { CK_UTF8, CK_ASCII, CK_LATIN1, CK_UTF16, CK_UTF32, CK_CHARMAP, CK_UTF8SIG, CK_UNICODE_ESCAPE, CK_UNDEFINED, CK_NOTTEXT, CK_OTHER };
#endif
enum { EH_STRICT, EH_IGNORE, EH_REPLACE, EH_BACKSLASH, EH_XML, EH_SURROGATEESCAPE, EH_SURROGATEPASS, EH_NAMEREPLACE, EH_UNKNOWN };

typedef struct { const uint32_t *d; int64_t n; int neg; uint32_t buf[2]; } bview;
typedef struct { const rt_name *name; rt_val v; int64_t seq; } ntab_ent;
typedef struct { int64_t used, live, cap; ntab_ent *ent; int64_t next; rt_dict *dict; } ntab;
typedef struct { rt_obj hdr; rt_val payload; } rt_pobj;
typedef struct {
    char *p;
    int64_t len;
    int is_bytes;
    int is_fd;
    int fd;
    rt_val orig;
} pfs_path;

/* ---------- inline internal helpers ---------- */

static inline void *arena_alloc(size_t n) { return rt_alloc_atomic(n); }
static inline int u8_lead_len(unsigned char c) { return c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4; }

static inline size_t utf8_valid_len(const unsigned char *s, size_t n)
{
    unsigned char c = s[0], lo = 0x80, hi = 0xBF;
    size_t need;
    if (c < 0x80) return 1;
    if (c >= 0xC2 && c <= 0xDF) need = 2;
    else if (c >= 0xE0 && c <= 0xEF) { need = 3; if (c == 0xE0) lo = 0xA0; else if (c == 0xED) hi = 0x9F; }
    else if (c >= 0xF0 && c <= 0xF4) { need = 4; if (c == 0xF0) lo = 0x90; else if (c == 0xF4) hi = 0x8F; }
    else return 0;
    if (n < need || s[1] < lo || s[1] > hi) return 0;
    for (size_t k = 2; k < need; k++) if (s[k] < 0x80 || s[k] > 0xBF) return 0;
    return need;
}

static inline bool index_ok(int64_t *i, int64_t len)
{
    if (*i < 0) *i += len;
    return *i >= 0 && *i < len;
}

static inline void range_bounds(const rt_range *r, rt_pint *start, rt_pint *stop, rt_pint *step)
{
    if (r->big) { *start = rt_val_to_pint(r->big[0]); *stop = rt_val_to_pint(r->big[1]); *step = rt_val_to_pint(r->big[2]); }
    else { *start = rt_pi(r->start); *stop = rt_pi(r->stop); *step = rt_pi(r->step); }
}

static inline rt_pint range_len_pint(const rt_range *r)
{
    return r->big ? rt_range_len_big(rt_val_to_pint(r->big[0]), rt_val_to_pint(r->big[1]), rt_val_to_pint(r->big[2])) : rt_pi((rt_int)r->len);
}

static inline uint64_t pint_hash64(rt_pint p) { return p.big ? (uint64_t)rt_big_hash(rt_val_big(p.big)) : (uint64_t)p.i; }

static inline void list_hint_check(rt_val x)
{
    if (rt_val_is_range(x) && rt_val_range_ptr(x)->len > (uint64_t)INT64_MAX) rt_fail("OverflowError", "Python int too large to convert to C ssize_t");
}

static inline rt_int vidx(rt_val v) { rt_int i; if (rt_big_to_i64(v, &i)) return i; rt_big_index_fail(0); }
static inline rt_int vcount(rt_val v) { rt_int i; if (rt_big_to_i64(v, &i)) return i; rt_big_index_fail(1); }
static inline rt_val by_val(int tag, rt_bytes *b) { return rt_val_bytes_tagged(tag, b); }
static inline bool by_strided(rt_val v) { return rt_val_is_memview(v) && rt_val_bytes_ptr(v)->stride != (rt_val_bytes_ptr(v)->itemsize ? rt_val_bytes_ptr(v)->itemsize : 1) && rt_val_bytes_ptr(v)->len != 1; }
static inline int by_rtag(rt_val recv) { return rt_val_is_bytearray(recv) ? RT_T_BYTEARRAY : RT_T_BYTES; }
static inline rt_val cstr_val(const char *s) { return rt_val_str((rt_str){ s, (int64_t)strlen(s) }); }
static inline bool is_name(const rt_name *n, const char *s) { return strcmp(n->s.p, s) == 0; }
static inline rt_class *cls_meta(rt_class *c) { return c->meta ? c->meta : &rt_type_type; }
static inline bool cls_is_meta(rt_class *c) { return c == &rt_type_type || rt_class_is_subclass(c, &rt_type_type); }
static inline bool is_not_impl(rt_val v) { return rt_is_not_impl_obj(v); }

/* ---------- rt_base.c ---------- */
extern void (*rt_fail_hook)(const char *error_name, const char *message);
#define rt_gc_stack_base (rt_tls_get()->stack_base)
extern size_t out_len;
extern int io_stdout_dirty;
extern int rt_argc_raw;
extern char **rt_argv_raw;
#define rt_stack_what (rt_tls_get()->stack_what)
extern void (*rt_throw_hook)(const char *name, const char *msg, int64_t len);
extern const char *(*rt_attr_err_suffix_hook)(const char *msg, char *buf, size_t cap);
extern void (*rt_io_flush_stdout_hook)(void);
extern void (*rt_io_flush_std_hook)(void);
extern rt_val (*rt_io_std_stream_hook)(int which);
extern rt_val (*rt_io_open_val_hook)(void);
extern rt_val (*rt_eval_val_hook)(void);
extern rt_val (*rt_exec_val_hook)(void);
extern rt_val (*rt_compile_val_hook)(void);
extern bool (*rt_dyn_import_hook)(rt_str full, rt_val *out);
extern void (*rt_atexit_run_hook)(void);
extern void (*rt_thread_shutdown_hook)(void);
rt_dict *rt_sys_modules(void);
extern void (*rt_gc_shutdown_hook)(void);
extern rt_str (*rt_big_to_str_hook)(rt_val a);
extern void (*rt_abc_check_abstract_hook)(rt_class *c);
#define rt_cls_ns_stack (rt_tls_get()->cls_ns_stack)
#define rt_cls_ns_top   (rt_tls_get()->cls_ns_top)

/* ---------- free-threaded runtime coordination, safepoints, and fine-grained locks ---------- */
enum { RT_GC_RUNNING = 0, RT_GC_SAFE = 1 };

typedef struct {
    int active;
} rt_gc_detach_guard;

#if defined(__unix__) || defined(__APPLE__)
typedef struct rt_rlock {
    pthread_mutex_t mu;
    rt_atomic_uptr owner;
    uint32_t depth;
} rt_rlock;
#define RT_RLOCK_INIT { PTHREAD_MUTEX_INITIALIZER, 0, 0 }
#else
typedef struct rt_rlock {
    rt_atomic_uptr owner;
    uint32_t depth;
} rt_rlock;
#define RT_RLOCK_INIT { 0, 0 }
#endif

extern rt_thread_state *rt_threads_head;
extern rt_rlock rt_name_lock;
extern rt_rlock rt_shape_lock;
extern rt_rlock rt_mro_lock;
extern rt_rlock rt_sbuf_lock;

void rt_mt_enable(void);
void rt_thread_register(rt_thread_state *ts, const void *stack_anchor, size_t stack_bytes);
void rt_thread_unregister(rt_thread_state *ts);
int64_t rt_os_thread_ident(void);
int64_t rt_os_native_tid(void);
int rt_stw_begin(const void *regs_ptr, size_t regs_size);
void rt_stw_end(void);
void rt_gc_detach_enter(rt_gc_detach_guard *g);
void rt_gc_detach_leave(rt_gc_detach_guard *g);
void rt_lock_acquire_slow(rt_rlock *lk);
void rt_lock_release_slow(rt_rlock *lk);
void rt_obj_lock_slow(const void *p);
void rt_obj_unlock_slow(const void *p);
void rt_ic_lock_slow(const void *p);
void rt_ic_unlock_slow(const void *p);
void rt_ic_write_begin_slow(const void *p);
void rt_ic_write_end_slow(const void *p);
static inline void rt_lock_acquire(rt_rlock *lk)   { if (rt_mt_is_active()) rt_lock_acquire_slow(lk); }
static inline void rt_lock_release(rt_rlock *lk)   { if (rt_mt_is_active()) rt_lock_release_slow(lk); }
static inline void rt_obj_lock(const void *p)      { if (rt_mt_is_active()) rt_obj_lock_slow(p); }
static inline void rt_obj_unlock(const void *p)    { if (rt_mt_is_active()) rt_obj_unlock_slow(p); }
static inline void rt_ic_lock(const void *p)       { if (rt_mt_is_active()) rt_ic_lock_slow(p); }
static inline void rt_ic_unlock(const void *p)     { if (rt_mt_is_active()) rt_ic_unlock_slow(p); }
static inline void rt_ic_write_begin(const void *p){ if (rt_mt_is_active()) rt_ic_write_begin_slow(p); }
static inline void rt_ic_write_end(const void *p)  { if (rt_mt_is_active()) rt_ic_write_end_slow(p); }
extern rt_atomic_u32 rt_ic_seq[64];
static inline rt_atomic_u32 *rt_ic_seq_slot(const void *p)
{
    uintptr_t x = (uintptr_t)p;
    return &rt_ic_seq[((x >> 7) ^ (x >> 13)) & 63u];
}
void rt_locks_unwind_to(int target_n);
void *rt_gc_mcache_alloc(void);
void rt_gc_mcache_release(void *mc);
extern int rt_finalizing;
extern rt_val rt_agen_firstiter;
extern rt_val rt_agen_finalizer;

typedef struct {
    int64_t (*hash)(rt_val v);
    rt_iter (*iter)(rt_val x);
    rt_bool (*eq)(rt_val a, rt_val b);
    int (*cmp)(rt_val a, rt_val b);
    rt_val (*add)(rt_val a, rt_val b);
    rt_val (*mul)(rt_val a, rt_int n);
    rt_val (*format)(rt_val fmt, rt_val args);
    rt_val (*getitem)(rt_val x, rt_val i);
    void (*setitem)(rt_val x, rt_val i, rt_val v);
    void (*delitem)(rt_val x, rt_val i);
    rt_val (*slice)(rt_val x, rt_bool ha, rt_int a, rt_bool hb, rt_int b, rt_bool hc, rt_int c);
    void (*setslice)(rt_val x, rt_val a, rt_val b, rt_val c, rt_val v, bool del);
    rt_bool (*contains)(rt_val c, rt_val item);
    void (*repr_sb)(rt_val v);
    rt_val (*call_method)(rt_val recv, const char *name, rt_val *args, int64_t nargs);
    rt_val (*decode_val)(rt_val b, rt_val *args, int64_t nargs);
} rt_bytes_ops_t;
extern const rt_bytes_ops_t *rt_bytes_ops;

typedef struct {
    int64_t (*frozen_hash)(rt_set *s);
    rt_iter (*iter)(rt_set *s);
    rt_bool (*iter_next)(rt_iter *it, rt_val *out);
    rt_bool (*eq)(const rt_set *a, const rt_set *b);
    rt_bool (*order)(rt_set *a, rt_set *b, int op);
    rt_val (*binop)(int op, rt_val a, rt_val b);
    rt_bool (*has)(rt_set *s, rt_val key);
    rt_val (*call_method)(rt_val recv, const char *name, rt_val *args, int64_t nargs);
} rt_set_ops_t;
extern const rt_set_ops_t *rt_set_ops;

typedef struct {
    int64_t (*py_hash)(const rt_complex *z);
    rt_bool (*eq)(rt_val a, rt_val b);
    rt_val (*add)(rt_val a, rt_val b);
    rt_val (*sub)(rt_val a, rt_val b);
    rt_val (*mul)(rt_val a, rt_val b);
    rt_val (*truediv)(rt_val a, rt_val b);
    rt_val (*pow)(rt_val a, rt_val b);
    rt_val (*neg)(const rt_complex *z);
    rt_val (*pos)(const rt_complex *z);
    rt_val (*abs_val)(const rt_complex *z);
    void (*repr_sb)(const rt_complex *z);
    rt_val (*call_method)(rt_val recv, const char *name, rt_val *args, int64_t nargs);
} rt_complex_ops_t;
extern const rt_complex_ops_t *rt_complex_ops;

typedef struct {
    int (*pl_base_kind)(rt_class *c);
    int64_t (*pl_obj_hash)(rt_val o, const char **bad);
    bool (*pl_iter)(rt_val o, rt_iter *it);
    bool (*pl_obj_py_hash)(rt_val o, const char **bad, int64_t *out);
    int (*pl_obj_kind)(rt_val v);
    rt_val (*pl_self)(rt_val v);
    bool (*pl_unwrap_tag)(rt_val *v, int tag);
    bool (*pl_obj_is_kind)(rt_val v, int tag);
    bool (*pl_slice_payload)(rt_val *x);
    bool (*pl_member)(rt_class *m, const rt_name *n, rt_val *out);
    bool (*pl_takes_args)(rt_class *c);
    bool (*check_hook)(rt_class *c, const char *meth, rt_val arg, bool *res);
    bool (*construct_hook)(rt_class *c, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw, rt_val *out);
    bool (*native_kw)(const rt_func *f, rt_val *pos, int64_t npos, const char *const *kn, rt_val *kv, int64_t nkw, rt_val *out);
    bool (*builtin_attr)(rt_class *c, const rt_name *n, rt_val *out);
    bool (*meta_attr)(rt_val recv, const rt_name *n, rt_val *out);
    bool (*super_fallback)(rt_val self, const rt_name *n, rt_val *args, int64_t nargs, rt_val *out);
    bool (*super_attr_fallback)(rt_val self, const rt_name *n, rt_val *out);
    bool (*slots_deny)(rt_class *c, const rt_name *name);
    bool (*is_desc)(rt_val v);
    rt_val (*dict_view)(rt_class *c);
    rt_val (*alloc)(rt_class *c, rt_val *args, int64_t nargs);
} rt_cls_ops_t;
extern const rt_cls_ops_t *rt_cls_ops;

static inline bool rt_unwrap_str(rt_val *v)
{
    return rt_val_is_str(*v) || (rt_val_is_obj(*v) && rt_cls_ops && rt_cls_ops->pl_unwrap_tag(v, RT_T_STR));
}

typedef struct {
    rt_val (*union_make)(rt_val a, rt_val b);
    rt_val (*ga_collect_params)(rt_val args);
    rt_val (*ga_getitem)(rt_val self, rt_val key);
} rt_typing_ops_t;
extern const rt_typing_ops_t *rt_typing_ops;

enum { RT_PYCMP_EQ = 0, RT_PYCMP_NE = 1, RT_PYCMP_LT = 2, RT_PYCMP_LE = 3, RT_PYCMP_GT = 4, RT_PYCMP_GE = 5 };
enum { RT_PYU_NEG = 0, RT_PYU_POS = 1, RT_PYU_INVERT = 2, RT_PYU_ABS = 3 };
enum {
    RT_PYOP_ADD = 0, RT_PYOP_SUB, RT_PYOP_MUL, RT_PYOP_MATMUL, RT_PYOP_TRUEDIV, RT_PYOP_FLOORDIV,
    RT_PYOP_MOD, RT_PYOP_POW, RT_PYOP_LSHIFT, RT_PYOP_RSHIFT, RT_PYOP_AND, RT_PYOP_OR, RT_PYOP_XOR,
    RT_PYOP_IADD, RT_PYOP_ISUB, RT_PYOP_IMUL, RT_PYOP_IMATMUL, RT_PYOP_ITRUEDIV, RT_PYOP_IFLOORDIV,
    RT_PYOP_IMOD, RT_PYOP_IPOW, RT_PYOP_ILSHIFT, RT_PYOP_IRSHIFT, RT_PYOP_IAND, RT_PYOP_IOR, RT_PYOP_IXOR
};

typedef struct {
    const char *(*type_name)(rt_val v);
    rt_val (*type_obj)(rt_val v);
    rt_bool (*is_same)(rt_val a, rt_val b);
    rt_bool (*truthy)(rt_val v);
    rt_int (*len)(rt_val v);
    int64_t (*hash)(rt_val v, const char **bad);
    rt_str (*to_str)(rt_val v);
    rt_str (*to_repr)(rt_val v);
    rt_str (*format)(rt_val v, rt_str spec);
    bool (*getattr)(rt_val v, const rt_name *n, rt_val *out);
    void (*setattr)(rt_val v, const rt_name *n, rt_val val);
    void (*delattr)(rt_val v, const rt_name *n);
    rt_val (*call)(rt_val v, rt_val *args, int64_t nargs);
    rt_val (*call_kw)(rt_val v, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw);
    rt_val (*call_method)(rt_val recv, const rt_name *n, rt_val *args, int64_t nargs);
    rt_val (*getitem)(rt_val v, rt_val key);
    void (*setitem)(rt_val v, rt_val key, rt_val val);
    void (*delitem)(rt_val v, rt_val key);
    rt_val (*slice)(rt_val v, rt_val a, rt_val b, rt_val c);
    void (*setslice)(rt_val v, rt_val a, rt_val b, rt_val c, rt_val val, bool del);
    rt_bool (*contains)(rt_val c, rt_val item);
    rt_iter (*iter)(rt_val v);
    rt_bool (*iter_next)(rt_iter *it, rt_val *out);
    rt_val (*next_builtin)(rt_val it, int has_default, rt_val dflt);
    rt_val (*richcmp)(int op, rt_val a, rt_val b);
    rt_bool (*cmp_bool)(int op, rt_val a, rt_val b);
    rt_val (*unary)(int op, rt_val a);
    rt_val (*binop)(int op, rt_val a, rt_val b);
    rt_val (*pow3)(rt_val a, rt_val b, rt_val c);
    rt_val (*with_enter)(rt_val mgr);
    rt_bool (*with_exit)(rt_val mgr, rt_val exc);
    rt_val (*with_exit_none)(rt_val mgr);
    rt_bool (*isinstance)(rt_val v, rt_val spec);
    rt_bool (*isinstance_kind)(rt_val v, int kind);
    rt_bool (*issubclass)(rt_val c, rt_val spec);
    rt_bool (*is_type)(rt_val v);
    rt_bool (*is_union)(rt_val v);
    rt_bool (*is_unionable)(rt_val v);
    rt_bool (*try_import)(rt_str name, rt_val *out);
    rt_bool (*exc_match)(rt_val exc, rt_val spec);
    rt_val (*dir_list)(rt_val v);
    rt_val (*to_int)(rt_val v);
    rt_val (*to_float)(rt_val v);
    rt_val (*to_index)(rt_val v);
    rt_bool (*callable)(rt_val v);
    rt_val (*divmod)(rt_val a, rt_val b);
    rt_val (*round_val)(rt_val *args, int64_t nargs);
    rt_iter (*reversed_iter)(rt_val v);
    void (*drain_dead)(void);
    void (*shutdown)(void);
} rt_pybridge_ops_t;
extern const rt_pybridge_ops_t *rt_pybridge_ops;

extern bool (*rt_ctypes_get_buf)(rt_val v, unsigned char **p, int64_t *len, int *ro);
void rt_cls_enable(void);

int rt_class_is_builtin(rt_class *c);

void out_flush(void);
void out_bytes(const char *p, size_t n);
int bit_length_u64(uint64_t x);
size_t fmt_int(rt_int v, char *out);
size_t fmt_float(double x, char *out);

/* ---------- rt_gc.c ---------- */
void rt_gc_register_class(rt_class *c);
void rt_gc_register_finalizer(rt_obj *o);
void rt_gc_register_finalizer_unique(rt_obj *o);
void rt_gc_mark_subclasses_del(rt_class *base);
int rt_gc_is_marked(const void *ptr);
int rt_gc_is_dead(const void *ptr);
int rt_gc_in_major(void);
void rt_gc_add_root_hook(void (*fn)(void));
void rt_gc_add_sweep_hook(void (*fn)(void));
void rt_gc_set_finalizer_runner(void (*fn)(rt_obj *o));
void rt_gc_set_weakref_drain(void (*fn)(void));
void rt_gc_scan_range(const void *base, size_t size);
void rt_gc_mark_ptr(uintptr_t addr);
void rt_gc_imm_begin(void);
void rt_gc_imm_end(void);
void rt_gc_enable_static_class_dirty_tracking(void);
void rt_gc_wb_ntab_slot(const void *tp);

/* ---------- rt_unicode.c ---------- */
int rt_uni_case_upper(uint32_t cp, uint32_t out[3]);
int rt_uni_case_lower(uint32_t cp, uint32_t out[3]);
int rt_uni_case_title(uint32_t cp, uint32_t out[3]);
int rt_uni_case_fold(uint32_t cp, uint32_t out[3]);
bool rt_uni_is_nonprintable(uint32_t cp);
bool rt_uni_is_cased(uint32_t cp);
bool rt_uni_is_case_ignorable(uint32_t cp);
bool rt_uni_is_alpha(uint32_t cp);
bool rt_uni_is_decimal(uint32_t cp);
bool rt_uni_is_digit(uint32_t cp);
bool rt_uni_is_numeric(uint32_t cp);
bool rt_uni_is_lower(uint32_t cp);
bool rt_uni_is_upper(uint32_t cp);
bool rt_uni_is_titlecat(uint32_t cp);
bool rt_uni_is_ident_start(uint32_t cp);
bool rt_uni_is_ident_cont(uint32_t cp);
int uni_decimal_digit(uint32_t cp);

/* ---------- rt_codecs.c ---------- */
bool rt_codec_lookup(const char *norm, int *kind_out, int *arg_out, const char **name_out);
uint32_t rt_codec_cm_char(int arg, unsigned char b);

/* ---------- rt_str.c ---------- */
#define g_sb (rt_tls_get()->sb)
rt_str make_str(const void *src, size_t n);
_Noreturn void fail_with_repr(const char *name, const char *what, rt_str s);
void trim_spaces(rt_str s, const unsigned char **pp, const unsigned char **ep);
rt_str ascii_for_number(rt_str s);
size_t scan_digits(const unsigned char **pp, const unsigned char *end, char *out);
uint32_t u8_decode(const unsigned char *p, int *n);
size_t u8_encode(uint32_t cp, char *o);
void sb_grow(size_t extra);
void sb_put(const char *s, size_t n);
void sb_puts(const char *s);
void sb_putc(char c);
void sb_cp(uint32_t cp);
rt_str sb_take(size_t mark);
void sb_hex(uint32_t v, int digits);
void sb_repr_str(rt_str s);
int64_t str_ncp(rt_str s);
int64_t cp_to_off(rt_str s, int64_t k);
int64_t slice_adjust3(int64_t len, bool ha, int64_t a, bool hb, int64_t b, bool hc, int64_t c, int64_t *pstart, int64_t *pstep, int64_t *pstop);
int64_t slice_adjust(int64_t len, bool ha, int64_t a, bool hb, int64_t b, bool hc, int64_t c, int64_t *pstart, int64_t *pstep);
bool cp_printable(uint32_t cp);
bool sigma_is_final(rt_str s, int64_t i, int n);

/* ---------- rt_big.c ---------- */
void bv_set(bview *v, rt_val x);
rt_val big_from_mag(const uint32_t *d, int64_t n, int neg);
rt_pint rt_str_to_pint_base(rt_str orig, int base, int is_bytes);

/* ---------- rt_cont.c ---------- */
int64_t mix64(uint64_t x);
uint64_t val_ident(rt_val v);
int64_t val_hash(rt_val v, const char **bad);
int64_t dict_find(rt_dict *d, rt_val key, int64_t h, int64_t *pslot);
rt_bool dict_lookup_name(rt_dict *d, const rt_name *n, rt_val *out);
void dict_set_name(rt_dict *d, const rt_name *n, rt_val v);
rt_bool dict_delete_name(rt_dict *d, const rt_name *n);
void dict_set_raw(rt_dict *d, rt_val key, rt_val v);
void dict_copy_from_exact(rt_dict *d, const rt_dict *o);
rt_tuple *rt_tuple_new_exact(int64_t n);
rt_iter iter_blank(int kind);
uint64_t siphash13(const unsigned char *src, size_t n);
size_t set_u8_decode(const unsigned char *p, size_t avail, uint32_t *out);
int64_t int_py_hash(int64_t v);
int64_t float_py_hash(double v);
int64_t str_py_hash(rt_str s);
int64_t py_hash(rt_val v, const char **bad);

static inline rt_bool rt_key_eq(rt_val a, rt_val b)
{
    if (rt_val_tag(a) == rt_val_tag(b)) {
        switch (rt_val_tag(a)) {
        case RT_T_INT: case RT_T_BOOL: return rt_val_i48(a) == rt_val_i48(b);
        case RT_T_STR: {
            const rt_str *sa = rt_val_str_ptr(a), *sb = rt_val_str_ptr(b);
            if (sa == sb) return true;
            if (sa->len != sb->len) return false;
            int64_t ha = ((const rt_str_box *)sa)->py_hash, hb = ((const rt_str_box *)sb)->py_hash;
            if (ha != -1 && hb != -1 && ha != hb) return false;
            return sa->len == 0 || memcmp(sa->p, sb->p, (size_t)sa->len) == 0;
        }
        case RT_T_OBJ:
            if (rt_val_obj_ptr(a) == rt_val_obj_ptr(b)) return true;
            break;
        case RT_T_TUPLE:
            if (rt_val_tuple_ptr(a) == rt_val_tuple_ptr(b)) return true;
            if (rt_val_tuple_ptr(a)->len != rt_val_tuple_ptr(b)->len) return false;
            if (rt_val_tuple_ptr(a)->py_hash != -1 && rt_val_tuple_ptr(b)->py_hash != -1 && rt_val_tuple_ptr(a)->py_hash != rt_val_tuple_ptr(b)->py_hash) return false;
            break;
        case RT_T_CLASS: return rt_val_class_ptr(a) == rt_val_class_ptr(b);
        case RT_T_FUNC: return rt_val_func_ptr(a) == rt_val_func_ptr(b);
        case RT_T_NONE: return true;
        default: break;
        }
    }
    return rt_val_eq(a, b);
}

/* ---------- rt_val.c ---------- */
#define rt_aug_on (rt_tls_get()->aug_on)
#define rt_aug_a  (rt_tls_get()->aug_a)
#define rt_aug_b  (rt_tls_get()->aug_b)
#define repr_n    (rt_tls_get()->repr_len)
extern const char *const list_methods[];
extern const char *const dict_methods[];
extern const char *const tuple_methods[];
extern const char *const str_methods[];
bool range_search(const rt_range *r, rt_val x, rt_pint *pos);
const char *tag_name(rt_val v);
_Noreturn void expected(const char *what, rt_val v);
bool view_setlike(rt_val v);
void slice_bound(rt_val v, bool *has, int64_t *out, bool is_range);
bool rt_obj_try_index(rt_val v, rt_val *out);
bool name_in(const char *name, const char *const *list);

/* ---------- rt_bytes.c ---------- */
_Noreturn void by_not_contiguous(void);
bool by_flat(rt_val v, const unsigned char **p, int64_t *n);
rt_bytes *by_alloc(int64_t len, int64_t cap);
rt_val by_new(int tag, const unsigned char *p, int64_t n);
rt_val by_empty(int tag);
bool by_buf(rt_val v, const unsigned char **p, int64_t *n);
bool by_dunder_bytes(rt_val o, rt_val *out);
rt_val by_take(int tag, size_t mark);
int by_codec(rt_val enc, const char *who, const char **canon);
int by_handler(rt_val e, const char *who);
_Noreturn void by_unknown_handler(rt_val e);
rt_val by_decode(const unsigned char *p, int64_t n, rt_val *args, int64_t nargs, const char *who);

/* ---------- rt_meth.c ---------- */
enum {
    RT_BM_NONE = 0,
    RT_BM_real,
    RT_BM_imag,
    RT_BM_numerator,
    RT_BM_denominator,
    RT_BM_start,
    RT_BM_stop,
    RT_BM_step,
    RT_BM_nbytes,
    RT_BM_readonly,
    RT_BM_itemsize,
    RT_BM_ndim,
    RT_BM_format,
    RT_BM_contiguous,
    RT_BM_c_contiguous,
    RT_BM_f_contiguous,
    RT_BM_shape,
    RT_BM_strides,
    RT_BM_DATA_LAST = RT_BM_strides,
    RT_BM___contains__,
    RT_BM___delitem__,
    RT_BM___eq__,
    RT_BM___getitem__,
    RT_BM___iter__,
    RT_BM___len__,
    RT_BM___setitem__,
    RT_BM___index__,
    RT_BM_DUNDER_CALL_LAST = RT_BM___index__,
    RT_BM_add, RT_BM_discard, RT_BM_append, RT_BM_as_integer_ratio, RT_BM_bit_count, RT_BM_bit_length,
    RT_BM_center, RT_BM_clear, RT_BM_conjugate, RT_BM_copy, RT_BM_count, RT_BM_decode, RT_BM_endswith,
    RT_BM_expandtabs, RT_BM_extend, RT_BM_fromkeys, RT_BM_find, RT_BM_get, RT_BM_index, RT_BM_insert,
    RT_BM_is_integer, RT_BM_isascii, RT_BM_isspace, RT_BM_items, RT_BM_join, RT_BM_keys, RT_BM_ljust,
    RT_BM_lower, RT_BM_lstrip, RT_BM_partition, RT_BM_pop, RT_BM_popitem, RT_BM_remove, RT_BM_removeprefix,
    RT_BM_removesuffix, RT_BM_replace, RT_BM_reverse, RT_BM_rfind, RT_BM_rindex, RT_BM_rjust,
    RT_BM_rpartition, RT_BM_rsplit, RT_BM_rstrip, RT_BM_setdefault, RT_BM_sort, RT_BM_split,
    RT_BM_splitlines, RT_BM_startswith, RT_BM_strip, RT_BM_update, RT_BM_upper, RT_BM_values, RT_BM_zfill,
    RT_BM_capitalize, RT_BM_casefold, RT_BM_difference, RT_BM_difference_update, RT_BM_encode, RT_BM_hex,
    RT_BM_intersection, RT_BM_intersection_update, RT_BM_isalnum, RT_BM_isalpha, RT_BM_isdecimal,
    RT_BM_isdigit, RT_BM_isdisjoint, RT_BM_isidentifier, RT_BM_islower, RT_BM_isnumeric, RT_BM_isprintable,
    RT_BM_issubset, RT_BM_issuperset, RT_BM_istitle, RT_BM_isupper, RT_BM_maketrans, RT_BM_swapcase,
    RT_BM_symmetric_difference, RT_BM_symmetric_difference_update, RT_BM_take_bytes, RT_BM_title,
    RT_BM_translate, RT_BM_union,
    RT_BM_to_bytes,
    RT_BM_NAMED_COUNT
};
extern _Thread_local rt_val *sort_keys;
extern _Thread_local rt_val *sort_keys_next;
extern bool bm_tab_ready;
void bm_tab_init(void);
int builtin_member_nm(rt_val recv, const rt_name *nm, rt_val *out);
bool bm_bound_call_kw(rt_val recv, rt_val fn, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw, rt_val *out);
void dict_update_from(rt_dict *d, rt_val src);
bool builtin_method_call_nm(rt_val recv, const rt_name *nm, rt_val *args, int64_t nargs, rt_val *out);
bool builtin_is_known_bm(rt_val recv, uint16_t bid);
bool builtin_type_method_by_tag_nm(int tag, int frozen, const rt_name *nm, rt_val *out);
bool builtin_pl_has_method_nm(int tag, int frozen, const rt_name *nm);
rt_val rt_str_maketrans(rt_val *args, int64_t nargs);

/* ---------- rt_obj.c (obj + sig + descr + suggest + payload + cls) ---------- */
extern const rt_name ntab_tomb;
extern const rt_name *rt_wk_names[RT_WK_COUNT];
extern bool rt_wk_inited;
void rt_wk_init(void);
static inline const rt_name *rt_wk(int k) { if (!rt_wk_inited) rt_wk_init(); return rt_wk_names[k]; }
extern int cls_live;
extern int abc_live;
extern rt_list *cls_created;
extern int descr_live;
extern rt_class notimpl_cls;
extern rt_class ellipsis_cls;
extern rt_func rt_code_fn_replace;
extern rt_func rt_code_fn_co_positions;
extern rt_func rt_code_fn_co_lines;
ntab_ent *ntab_find(const ntab *t, const rt_name *n);
void ntab_put(ntab **tp, const rt_name *n, rt_val v);
void rt_obj_extra_put(rt_obj *o, const rt_name *name, rt_val v);
rt_str rt_obj_extra_ns_repr(const rt_obj *o);
void class_ready(rt_class *c);
static inline void rt_class_ready_inline(rt_class *c) { if (!(c->ready & RT_CLS_READY)) (class_ready)(c); }
#define class_ready(c) rt_class_ready_inline(c)
bool mro_method(rt_class *c, const rt_name *n, rt_val *fn);
rt_val call_self(rt_val fn, rt_val self, rt_val *args, int64_t nargs);
rt_val rt_call_special_kw(rt_val o, rt_class *c, rt_val fn, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw);
extern rt_class rt_type_getset_descriptor, rt_type_member_descriptor;
rt_val class_construct(rt_class *c, rt_val *args, int64_t nargs);
rt_val class_construct_plain(rt_class *c, rt_val *args, int64_t nargs);
bool obj_dunder(rt_val o, const char *name, rt_val *args, int64_t nargs, rt_val *out);
bool obj_dunder_nm(rt_val o, const rt_name *nm, rt_val *args, int64_t nargs, rt_val *out);
bool obj_find(rt_val recv, const rt_name *n, rt_val *out, bool *bind);
bool class_find(rt_class *c, const rt_name *n, rt_val *out);
bool object_attr(rt_val recv, const rt_name *n, bool probe, rt_val *out);
bool attr_lookup(rt_val recv, const rt_name *n, rt_val *out);
rt_val rt_raw_getattr(rt_val o, const rt_name *name);
bool super_find(rt_class *cls, rt_val self, const rt_name *n, rt_val *out, bool *bind);
rt_val super_class_get(rt_val cls, rt_val v);
void rt_raw_setattr(rt_val o, const rt_name *name, rt_val v);
void rt_raw_delattr(rt_val o, const rt_name *name);
rt_val call_func_kw(const rt_func *fn, rt_val *pos, int64_t npos, const char *const *kn, rt_val *kv, int64_t nkw);
void sg_note(rt_val e, const char *msg);
const char *sg_suffix(rt_val exc, char *buf, size_t cap);
const char *sg_fallback_suffix(const char *msg, char *buf, size_t cap);
rt_val rt_dir_default(rt_val x);
rt_val rt_dir_val(rt_val x);
void descr_init(void);
rt_val descr_get(rt_val d, rt_val inst, bool has_inst, rt_class *owner);
int descr_kind(rt_val v);
rt_val cls_dict_snapshot(rt_class *c);
rt_val cls_type_call(rt_val *a, int64_t n);
bool obj_native_attr(rt_val recv, const rt_name *n, rt_val *out);
rt_val rt_slice_new(rt_val start, rt_val stop, rt_val step);
bool rt_slice_unpack(rt_val v, rt_val *start, rt_val *stop, rt_val *step);

/* ---------- rt_exc.c ---------- */
extern bool rt_exc_inited;
rt_val oserror_new(rt_class *c, rt_val *args, int64_t nargs);
rt_val exc_new_instance(rt_class *c, rt_val *args, int64_t nargs);

/* ---------- rt_iterfn.c ---------- */
rt_bool f3_isinstance_plain(rt_val x, rt_class *c);

/* ---------- rt_core.c & native cores ---------- */
extern rt_class itl_ns_class;
void nm_set(rt_obj *m, const char *attr, rt_val v);
void rt_native_register(const char *name, void (*build)(rt_obj *m));
rt_val sys_cstr(const char *s);
rt_val sys_func_val(rt_func *f);
void io_set_prop(rt_class *cls, const char *name, rt_func *getter);
int64_t tm_int_arg(rt_val v);
_Noreturn void pfs_error(int e, rt_val filename, rt_val filename2);
void pfs_get_path(rt_val v, const char *fname, const char *argname, int allow_fd, pfs_path *out);
rt_val tm_sleep(rt_val *a, int64_t n);

/* ---------- rt_core_ast.c ---------- */
enum {
    RT_AST_AST = 0,
    /* Abstract bases (1..12) */
    RT_AST_MOD,
    RT_AST_STMT,
    RT_AST_EXPR,
    RT_AST_EXPR_CONTEXT,
    RT_AST_BOOLOP,
    RT_AST_OPERATOR,
    RT_AST_UNARYOP,
    RT_AST_CMPOP,
    RT_AST_EXCEPTHANDLER,
    RT_AST_TYPE_IGNORE,
    RT_AST_PATTERN,
    RT_AST_TYPE_PARAM,
    /* mod subclasses */
    RT_AST_MODULE,
    RT_AST_INTERACTIVE,
    RT_AST_EXPRESSION,
    RT_AST_FUNCTION_TYPE,
    /* stmt subclasses */
    RT_AST_FUNCTION_DEF,
    RT_AST_ASYNC_FUNCTION_DEF,
    RT_AST_CLASS_DEF,
    RT_AST_RETURN,
    RT_AST_DELETE,
    RT_AST_ASSIGN,
    RT_AST_TYPE_ALIAS,
    RT_AST_AUG_ASSIGN,
    RT_AST_ANN_ASSIGN,
    RT_AST_FOR,
    RT_AST_ASYNC_FOR,
    RT_AST_WHILE,
    RT_AST_IF,
    RT_AST_WITH,
    RT_AST_ASYNC_WITH,
    RT_AST_MATCH,
    RT_AST_RAISE,
    RT_AST_TRY,
    RT_AST_TRY_STAR,
    RT_AST_ASSERT,
    RT_AST_IMPORT,
    RT_AST_IMPORT_FROM,
    RT_AST_GLOBAL,
    RT_AST_NONLOCAL,
    RT_AST_EXPR_STMT,
    RT_AST_PASS,
    RT_AST_BREAK,
    RT_AST_CONTINUE,
    /* expr subclasses */
    RT_AST_BOOL_OP,
    RT_AST_NAMED_EXPR,
    RT_AST_BIN_OP,
    RT_AST_UNARY_OP,
    RT_AST_LAMBDA,
    RT_AST_IF_EXP,
    RT_AST_DICT,
    RT_AST_SET,
    RT_AST_LIST_COMP,
    RT_AST_SET_COMP,
    RT_AST_DICT_COMP,
    RT_AST_GENERATOR_EXP,
    RT_AST_AWAIT,
    RT_AST_YIELD,
    RT_AST_YIELD_FROM,
    RT_AST_COMPARE,
    RT_AST_CALL,
    RT_AST_FORMATTED_VALUE,
    RT_AST_INTERPOLATION,
    RT_AST_JOINED_STR,
    RT_AST_TEMPLATE_STR,
    RT_AST_CONSTANT,
    RT_AST_ATTRIBUTE,
    RT_AST_SUBSCRIPT,
    RT_AST_STARRED,
    RT_AST_NAME,
    RT_AST_LIST,
    RT_AST_TUPLE,
    RT_AST_SLICE,
    /* expr_context */
    RT_AST_LOAD,
    RT_AST_STORE,
    RT_AST_DEL,
    /* boolop */
    RT_AST_AND,
    RT_AST_OR,
    /* operator */
    RT_AST_ADD,
    RT_AST_SUB,
    RT_AST_MULT,
    RT_AST_MAT_MULT,
    RT_AST_DIV,
    RT_AST_MOD_OP,
    RT_AST_POW,
    RT_AST_LSHIFT,
    RT_AST_RSHIFT,
    RT_AST_BIT_OR,
    RT_AST_BIT_XOR,
    RT_AST_BIT_AND,
    RT_AST_FLOOR_DIV,
    /* unaryop */
    RT_AST_INVERT,
    RT_AST_NOT,
    RT_AST_UADD,
    RT_AST_USUB,
    /* cmpop */
    RT_AST_EQ,
    RT_AST_NOT_EQ,
    RT_AST_LT,
    RT_AST_LT_E,
    RT_AST_GT,
    RT_AST_GT_E,
    RT_AST_IS,
    RT_AST_IS_NOT,
    RT_AST_IN,
    RT_AST_NOT_IN,
    /* excepthandler */
    RT_AST_EXCEPT_HANDLER,
    /* type_ignore */
    RT_AST_TYPE_IGNORE_NODE,
    /* pattern */
    RT_AST_MATCH_VALUE,
    RT_AST_MATCH_SINGLETON,
    RT_AST_MATCH_SEQUENCE,
    RT_AST_MATCH_MAPPING,
    RT_AST_MATCH_CLASS,
    RT_AST_MATCH_STAR,
    RT_AST_MATCH_AS,
    RT_AST_MATCH_OR,
    /* type_param */
    RT_AST_TYPE_VAR,
    RT_AST_PARAM_SPEC,
    RT_AST_TYPE_VAR_TUPLE,
    /* direct AST concrete subclasses */
    RT_AST_COMPREHENSION,
    RT_AST_ARGUMENTS,
    RT_AST_ARG,
    RT_AST_KEYWORD,
    RT_AST_ALIAS,
    RT_AST_WITHITEM,
    RT_AST_MATCH_CASE,
    RT_AST_COUNT
};

void rt_ast_init_types(void);
rt_class *rt_ast_class(int id);
rt_val rt_ast_node_new(int id);
void rt_ast_set_field(rt_val node, const char *name, rt_val val);
void rt_ast_set_loc(rt_val node, int lineno, int col_offset, int end_lineno, int end_col_offset);
bool rt_ast_is_node(rt_val v);

#endif
