/* canopy runtime: contract in docs/DESIGN.md, "Runtime API".
 * Needs only libc and libm. Standard C11 and nothing else: no compiler extension (no builtin functions, no 128-bit integer type, no
 * attributes, no statement expressions); tests/run_tests.py greps the runtime and the generated C for the banned spellings.
 * Warning free under -std=c11 -pedantic-errors -Wall -Wextra -Werror. */
#ifndef RT_H
#define RT_H

#if !defined(__APPLE__) && defined(__unix__)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#endif

#include <math.h>
#include <setjmp.h>
#if !defined(__STDC_NO_ATOMICS__)
#include <stdatomic.h>
#endif
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if !defined(__STDC_NO_ATOMICS__)
typedef _Atomic int rt_atomic_int;
typedef _Atomic uint32_t rt_atomic_u32;
typedef _Atomic uint64_t rt_atomic_u64;
typedef _Atomic uintptr_t rt_atomic_uptr;
typedef _Atomic size_t rt_atomic_size;
#define RT_ATOMIC_LOAD_RELAXED(p)         atomic_load_explicit((p), memory_order_relaxed)
#define RT_ATOMIC_LOAD_ACQ(p)             atomic_load_explicit((p), memory_order_acquire)
#define RT_ATOMIC_LOAD_SC(p)              atomic_load_explicit((p), memory_order_seq_cst)
#define RT_ATOMIC_STORE_RELAXED(p, v)     atomic_store_explicit((p), (v), memory_order_relaxed)
#define RT_ATOMIC_STORE_REL(p, v)         atomic_store_explicit((p), (v), memory_order_release)
#define RT_ATOMIC_STORE_SC(p, v)          atomic_store_explicit((p), (v), memory_order_seq_cst)
#define RT_ATOMIC_ADD_RELAXED(p, v)       atomic_fetch_add_explicit((p), (v), memory_order_relaxed)
#define RT_ATOMIC_OR_RELAXED(p, v)        atomic_fetch_or_explicit((p), (v), memory_order_relaxed)
#define RT_ATOMIC_CAS_ACQREL(p, exp, des) atomic_compare_exchange_strong_explicit((p), (exp), (des), memory_order_acq_rel, memory_order_acquire)
#define RT_ATOMIC_FENCE_ACQ()             atomic_thread_fence(memory_order_acquire)
#define RT_ATOMIC_FENCE_REL()             atomic_thread_fence(memory_order_release)
#else
typedef volatile int rt_atomic_int;
typedef volatile uint32_t rt_atomic_u32;
typedef volatile uint64_t rt_atomic_u64;
typedef volatile uintptr_t rt_atomic_uptr;
typedef volatile size_t rt_atomic_size;
#define RT_ATOMIC_LOAD_RELAXED(p)         (*(p))
#define RT_ATOMIC_LOAD_ACQ(p)             (*(p))
#define RT_ATOMIC_LOAD_SC(p)              (*(p))
#define RT_ATOMIC_STORE_RELAXED(p, v)     (*(p) = (v))
#define RT_ATOMIC_STORE_REL(p, v)         (*(p) = (v))
#define RT_ATOMIC_STORE_SC(p, v)          (*(p) = (v))
#define RT_ATOMIC_ADD_RELAXED(p, v)       ((*(p) += (v)) - (v))
#define RT_ATOMIC_OR_RELAXED(p, v)        ((*(p) |= (v)))
#define RT_ATOMIC_CAS_ACQREL(p, exp, des) ((*(p) == *(exp)) ? (*(p) = (des), 1) : (*(exp) = *(p), 0))
#define RT_ATOMIC_FENCE_ACQ()             ((void)0)
#define RT_ATOMIC_FENCE_REL()             ((void)0)
#endif

extern rt_atomic_int rt_mt_active;      /* 0 until first worker thread spawns; gates all MT locks & safepoints */
extern rt_atomic_int rt_gc_stw_req;     /* 1 while a stop-the-world GC pause is requested */
extern rt_atomic_int rt_main_interrupt_pending; /* non-zero when _thread.interrupt_main() signaled the main thread */
#ifdef RT_SINGLE_THREADED
static inline int rt_mt_is_active(void) { return 0; }
#else
static inline int rt_mt_is_active(void) { return RT_ATOMIC_LOAD_RELAXED(&rt_mt_active); }
#endif
void rt_gc_safepoint_slow(void);
static inline void rt_gc_safepoint(void) { if (RT_ATOMIC_LOAD_RELAXED(&rt_gc_stw_req) || RT_ATOMIC_LOAD_RELAXED(&rt_main_interrupt_pending)) rt_gc_safepoint_slow(); }

typedef int64_t rt_int;
typedef double rt_float;
typedef bool rt_bool;
typedef int8_t rt_none;
#define RT_NONE ((rt_none)0)
typedef struct { const char *p; int64_t len; } rt_str;                    /* len in bytes */
typedef struct rt_str_box { rt_str s; int64_t py_hash; } rt_str_box;      /* boxed str with lazy cached CPython SipHash-1-3 (-1 = uncomputed) */
typedef struct { const char *data; uint32_t count; } rt_str_chunk;        /* NUL-delimited static string pool chunk (decoded len <= 3900) */
void rt_sbox_init(rt_str_box *dst, const rt_str_chunk *chunks, size_t nchunks, const uint16_t *lens);
#define RT_STR(lit) ((rt_str){ "" lit, (int64_t)(sizeof("" lit) - 1) })   /* literal with escapes, embedded NULs ok */

void rt_init(void);                    /* stdout buffer, string arena */
void rt_init_args(int argc, char **argv);   /* builds rt_argv (sys.argv) from main's argc/argv; call right after rt_init */
void rt_finish(void);                  /* flush stdout */

/* Recursion depth. The module body is frame 1 (rt_init), every Python function adds one; CPython's limit
 * is 1000 frames, so a simple recursive f(n) works up to n == 998 exactly like python3 (3.12 to 3.15). */
#define RT_RECURSION_LIMIT 1000
#define RT_NEST_LIMIT 50000            /* CPython 3.15 walks lists nested ~65000 deep (C stack based), unlike 1000 calls */
_Noreturn void rt_recursion_fail(void);

_Noreturn void rt_fail(const char *error_name, const char *message);   /* flush stdout, `Name: msg` on stderr, exit(1) */
_Noreturn void rt_overflow(void);                                      /* OverflowError: integer result does not fit in 64 bits */
_Noreturn void rt_assert_fail(void);                                   /* AssertionError */
_Noreturn void rt_assert_fail_msg(rt_str message);                     /* AssertionError: message */
_Noreturn void rt_unreachable(void);
_Noreturn void rt_unbound(const char *name);          /* UnboundLocalError: cannot access local variable 'name' where it is not associated with a value */
_Noreturn void rt_unbound_global(const char *name);   /* NameError: name 'name' is not defined (module-level variable read before its assignment) */

/* Checked int64 arithmetic in plain C11 (docs/DESIGN.md, "Portable C"). Sums and differences are computed on uint64_t, where wrap-around is
 * defined, and the overflow is read off the sign bits; rt_wrap gives the int64_t with the same bits back. */
static inline rt_int rt_wrap(uint64_t u) { return u <= (uint64_t)INT64_MAX ? (rt_int)u : -(rt_int)(~u) - 1; }
static inline rt_int rt_add(rt_int a, rt_int b)
{
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b, ur = ua + ub;
    if (((ua ^ ur) & (ub ^ ur)) >> 63) rt_overflow();          /* a and b share a sign that the sum does not have */
    return rt_wrap(ur);
}
static inline rt_int rt_sub(rt_int a, rt_int b)
{
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b, ur = ua - ub;
    if (((ua ^ ub) & (ua ^ ur)) >> 63) rt_overflow();          /* a and b differ in sign and the difference's sign is not a's */
    return rt_wrap(ur);
}
rt_int rt_mul_slow(rt_int a, rt_int b);                         /* exact (the full 128-bit product); OverflowError when it does not fit */
static inline rt_int rt_mul(rt_int a, rt_int b)
{
    if (((((uint64_t)a + UINT64_C(0x80000000)) | ((uint64_t)b + UINT64_C(0x80000000))) >> 32) == 0)
        return a * b;
    double p = (double)a * (double)b;      /* three roundings, below 1e-15 relative: |p| < 9.2e18 means |a * b| < 2**63 */
    if (p > -9.2e18 && p < 9.2e18) return rt_wrap((uint64_t)a * (uint64_t)b);
    return rt_mul_slow(a, b);
}
/* A 128-bit two's complement integer hi:lo, the plain C11 stand-in for the 128-bit integer type some compilers add. */
typedef struct { uint64_t lo, hi; } rt_wide;
rt_wide rt_wide_mul_i64(rt_int a, rt_int b);
double rt_wide_to_double(rt_wide w);                            /* rounded to nearest even, like CPython's int -> float */
static inline void rt_wide_add_i64(rt_wide *w, rt_int v)
{
    uint64_t u = (uint64_t)v, lo = w->lo + u;
    w->hi += (uint64_t)0 - (u >> 63) + (uint64_t)(lo < w->lo);  /* the sign extension of v, plus the carry */
    w->lo = lo;
}
static inline rt_bool rt_wide_to_i64(rt_wide w, rt_int *out)    /* false when the value is outside int64 */
{
    if (w.hi == 0 && w.lo <= (uint64_t)INT64_MAX) { *out = (rt_int)w.lo; return true; }
    if (w.hi == UINT64_MAX && w.lo > (uint64_t)INT64_MAX) { *out = rt_wrap(w.lo); return true; }
    return false;
}
static inline rt_int rt_neg(rt_int a) { if (a == INT64_MIN) rt_overflow(); return -a; }
static inline rt_int rt_abs(rt_int a) { if (a == INT64_MIN) rt_overflow(); return a < 0 ? -a : a; }
rt_int rt_floordiv(rt_int, rt_int);  rt_int rt_mod(rt_int, rt_int);   /* ZeroDivisionError; floor semantics */
rt_int rt_pow(rt_int base, rt_int exp);                                 /* exp >= 0 guaranteed by the checker */
rt_int rt_shl(rt_int a, rt_int n);                                      /* a << n: n < 0 ValueError, result checked for 64 bits */
rt_int rt_shr(rt_int a, rt_int n);                                      /* a >> n (arithmetic): n < 0 ValueError, n >= 64 gives 0 or -1 */
rt_float rt_truediv_int(rt_int, rt_int);                                /* correctly rounded */
rt_float rt_truediv(rt_float, rt_float);
rt_float rt_floordiv_f(rt_float, rt_float);  rt_float rt_mod_f(rt_float, rt_float);  rt_float rt_pow_f(rt_float, rt_float);
int rt_cmp_if(rt_int a, rt_float b);  int rt_cmp_fi(rt_float a, rt_int b);   /* exact: -1, 0, 1, or 2 if unordered (NaN) */

rt_str rt_str_concat(rt_str, rt_str);  rt_str rt_str_repeat(rt_str, rt_int);  rt_int rt_str_len(rt_str);   /* code points */
int rt_str_cmp(rt_str, rt_str);        rt_bool rt_str_eq(rt_str, rt_str);
rt_bool rt_str_in(rt_str needle, rt_str haystack);                       /* needle in haystack; '' in s is True */
rt_str rt_str_append(rt_str a, rt_str b);                                /* a + b for `s += x`: extends a's buffer in place when it can, else copies with spare room */

rt_str rt_int_to_str(rt_int);  rt_str rt_float_to_str(rt_float);   /* float: CPython repr */
static inline rt_str rt_bool_to_str(rt_bool b) { return b ? RT_STR("True") : RT_STR("False"); }
rt_int rt_float_to_int(rt_float);  rt_int rt_str_to_int(rt_str);  rt_float rt_str_to_float(rt_str);

void rt_write(rt_str);  void rt_write_int(rt_int);  void rt_write_float(rt_float);
static inline void rt_write_bool(rt_bool b) { rt_write(rt_bool_to_str(b)); }

uint64_t rt_range_len(rt_int start, rt_int stop, rt_int step);          /* ValueError on step 0 */
static inline rt_int rt_range_at(rt_int start, rt_int step, uint64_t k) /* start + k*step, wrapping arithmetic */
{
    return (rt_int)((uint64_t)start + k * (uint64_t)step);
}

/* ---------- Num: the value type of a `float` slot an int can flow into (docs/DESIGN.md, "Float slots holding an int") ----------
 * An int stays an int, a float stays a float; every operation follows CPython's int/float rules by tag. */
/* ================= tagged value rt_val (docs/DESIGN.md M2.7; the milestone-1 rt_num is its numeric subset) =================
 * Tags 0..2 are the milestone-1 RT_NUM_* values. A bool keeps its value in v.i (0/1), exactly like rt_num; the union member
 * `b` is documentation only: read a bool through v.i or rt_val_as_bool. A str is a pointer to an arena allocated rt_str header
 * (rt_val_str copies the 16 byte header, not the characters). Nothing is ever freed (arena). */
#define RT_T_INT 0
#define RT_T_FLOAT 1
#define RT_T_BOOL 2
#define RT_T_NONE 3
#define RT_T_STR 4
#define RT_T_LIST 5
#define RT_T_DICT 6
#define RT_T_TUPLE 7
#define RT_T_OBJ 8
#define RT_T_CLASS 9
#define RT_T_FUNC 10
#define RT_T_VIEW 11            /* dict.keys() / values() / items() result (additional tag) */
#define RT_T_RANGE 12           /* range(...) as a value (additional tag) */
#define RT_T_BOUND 13           /* bound method `o.m` as a value (additional tag): v.m = { self, function } */
#define RT_T_SET 14             /* set and frozenset (one tag: rt_set.frozen tells them apart) */
#define RT_T_BYTES 16           /* bytes (immutable): v.by */
#define RT_T_BYTEARRAY 17       /* bytearray: v.by, grows in place */
#define RT_T_MEMVIEW 18         /* memoryview of a bytes-like object: v.by shares the source's bytes */
#define RT_T_BIG 15             /* an int outside int64 (v.bg): runtime/rt_big.inc, "big ints" below; IS_NUM and IS_INTLIKE include it */
#define RT_T_COMPLEX 19         /* complex number: v.cx (double re, double im) */
#define RT_T_PYOBJ 20           /* opt-in libpython bridge handle (v.py, GC-tracked): runtime/rt_pybridge.inc */
#define RT_SET_NULL 254         /* internal: unused slot of a set table (RT_T_DUMMY marks a deleted one) */
#define RT_T_DUMMY 255          /* internal: deleted dict entry */

typedef struct rt_val rt_val;
typedef struct rt_list rt_list;
typedef struct rt_tuple rt_tuple;
typedef struct rt_dict rt_dict;
typedef struct rt_obj rt_obj;
typedef struct rt_shape rt_shape;
typedef struct rt_class rt_class;
typedef struct rt_func rt_func;
typedef struct rt_view rt_view;
typedef struct rt_range rt_range;
typedef struct rt_bound rt_bound;
typedef struct rt_bytes rt_bytes;
typedef struct rt_set rt_set;
typedef struct rt_big rt_big;
typedef struct rt_complex rt_complex;
typedef struct rt_pyobj rt_pyobj;

/* 8-byte NaN-boxed rt_val (plain portable ISO C11, 64-bit platforms):
 *   Plane 0x0000: RT_T_INT         48-bit two's-complement signed integer in bits 47..0
 *                                  (int 0 == all-zero bits, so C {0}/calloc/memset(0) is int 0).
 *   Plane 0x0001: Immediates       0x0001_0000_0000_0000 = False (RT_T_BOOL)
 *                                  0x0001_0000_0000_0001 = True  (RT_T_BOOL)
 *                                  0x0001_0001_0000_0000 = None  (RT_T_NONE)
 *                                  0x0001_0002_0000_0000 = RT_SET_NULL
 *                                  0x0001_0003_0000_0000 = RT_T_DUMMY
 *   Plane 0x0002: Pointers 4..11   bits 47..3 = 8-byte-aligned pointer, bits 2..0 = subtag 0..7
 *                                  (STR=0, LIST=1, DICT=2, TUPLE=3, OBJ=4, CLASS=5, FUNC=6, VIEW=7)
 *   Plane 0x0003: Pointers 12..19  bits 47..3 = 8-byte-aligned pointer, bits 2..0 = subtag 0..7
 *                                  (RANGE=0, BOUND=1, SET=2, BIG=3, BYTES=4, BYTEARRAY=5, MEMVIEW=6, COMPLEX=7)
 *   Plane 0x0004: Pointers 20..27  bits 47..3 = 8-byte-aligned pointer, bits 2..0 = subtag 0..7
 *                                  (PYOBJ=0)
 *   Planes 0x0005..0xFFFD: RT_T_FLOAT
 *                                  IEEE-754 double bits + RT_DBL_OFFSET (0x0005_0000_0000_0000ULL),
 *                                  all NaNs canonicalized to +/-0x7FF8_0000_0000_0000ULL (sign preserved). */
#define RT_DBL_OFFSET         UINT64_C(0x0005000000000000)
#define RT_INT48_MASK         UINT64_C(0x0000FFFFFFFFFFFF)
#define RT_INT48_SIGN         UINT64_C(0x0000800000000000)
#define RT_INT48_MIN          (-((int64_t)1 << 47))
#define RT_INT48_MAX          (((int64_t)1 << 47) - 1)
#define RT_PTR_MASK           UINT64_C(0x0000FFFFFFFFFFF8)
#define RT_PTR_TAG_MASK       UINT64_C(0xFFFF000000000007)
#define RT_PTR_TAG_BITS(p, s) (((uint64_t)(p) << 48) | (uint64_t)(s))

#define RT_VAL_FALSE_BITS     UINT64_C(0x0001000000000000)
#define RT_VAL_NONE_BITS      UINT64_C(0x0001000100000000)
#define RT_VAL_SET_NULL_BITS  UINT64_C(0x0001000200000000)
#define RT_VAL_DUMMY_BITS     UINT64_C(0x0001000300000000)

#define RT_TAG_STR            RT_PTR_TAG_BITS(2, 0)
#define RT_TAG_LIST           RT_PTR_TAG_BITS(2, 1)
#define RT_TAG_DICT           RT_PTR_TAG_BITS(2, 2)
#define RT_TAG_TUPLE          RT_PTR_TAG_BITS(2, 3)
#define RT_TAG_OBJ            RT_PTR_TAG_BITS(2, 4)
#define RT_TAG_CLASS          RT_PTR_TAG_BITS(2, 5)
#define RT_TAG_FUNC           RT_PTR_TAG_BITS(2, 6)
#define RT_TAG_VIEW           RT_PTR_TAG_BITS(2, 7)
#define RT_TAG_RANGE          RT_PTR_TAG_BITS(3, 0)
#define RT_TAG_BOUND          RT_PTR_TAG_BITS(3, 1)
#define RT_TAG_SET            RT_PTR_TAG_BITS(3, 2)
#define RT_TAG_BIG            RT_PTR_TAG_BITS(3, 3)
#define RT_TAG_BYTES          RT_PTR_TAG_BITS(3, 4)
#define RT_TAG_BYTEARRAY      RT_PTR_TAG_BITS(3, 5)
#define RT_TAG_MEMVIEW        RT_PTR_TAG_BITS(3, 6)
#define RT_TAG_COMPLEX        RT_PTR_TAG_BITS(3, 7)
#define RT_TAG_PYOBJ          RT_PTR_TAG_BITS(4, 0)

#define RT_VAL_INT_INIT(i)    { ((uint64_t)(int64_t)(i)) & RT_INT48_MASK }
#define RT_VAL_BOOL_INIT(b)   { RT_VAL_FALSE_BITS | (uint64_t)((b) ? 1u : 0u) }
#define RT_VAL_NONE_INIT      { RT_VAL_NONE_BITS }
#define RT_VAL_DUMMY_INIT     { RT_VAL_DUMMY_BITS }

struct rt_val {
    uint64_t bits;
};
_Static_assert(sizeof(void *) == 8, "Canopy NaN-boxed rt_val requires a 64-bit platform");
_Static_assert(sizeof(rt_val) == 8, "NaN-boxed rt_val must be 8 bytes");

rt_val rt_big_from_i64(rt_int i);
bool rt_big_to_i64(rt_val v, rt_int *out);
rt_int rt_big_to_i64_unchecked(rt_val v);

static inline bool rt_int_fits_i48(rt_int i) { return (((uint64_t)i + RT_INT48_SIGN) >> 48) == 0u; }
static inline bool rt_val_is_ptr(rt_val v) { return ((v.bits >> 48) - 2u) <= 2u; }
static inline void *rt_val_ptr(rt_val v) { return (void *)(uintptr_t)(v.bits & RT_PTR_MASK); }

static inline uint8_t rt_val_tag(rt_val v)
{
    uint64_t hi = v.bits >> 48;
    if (hi >= 5u) return RT_T_FLOAT;
    if (hi == 0u) return RT_T_INT;
    if (hi >= 2u) return (uint8_t)(4u + ((hi - 2u) << 3) + (v.bits & 7u));
    uint32_t sub = (uint32_t)(v.bits >> 32) & 0xFFFFu;
    if (sub == 0u) return RT_T_BOOL;
    if (sub == 1u) return RT_T_NONE;
    return sub == 2u ? RT_SET_NULL : RT_T_DUMMY;
}

static inline bool rt_val_is_int(rt_val v)       { return (v.bits >> 48) == 0u; }
static inline bool rt_val_is_float(rt_val v)     { return v.bits >= RT_DBL_OFFSET; }
static inline bool rt_val_is_bool(rt_val v)      { return (v.bits >> 1) == (RT_VAL_FALSE_BITS >> 1); }
static inline bool rt_val_is_none(rt_val v)      { return v.bits == RT_VAL_NONE_BITS; }
static inline bool rt_val_is_set_null(rt_val v)  { return v.bits == RT_VAL_SET_NULL_BITS; }
static inline bool rt_val_is_dummy(rt_val v)     { return v.bits == RT_VAL_DUMMY_BITS; }
static inline bool rt_val_is_str(rt_val v)       { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_STR; }
static inline bool rt_val_is_list(rt_val v)      { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_LIST; }
static inline bool rt_val_is_dict(rt_val v)      { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_DICT; }
static inline bool rt_val_is_tuple(rt_val v)     { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_TUPLE; }
static inline bool rt_val_is_obj(rt_val v)       { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_OBJ; }
static inline bool rt_val_is_class(rt_val v)     { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_CLASS; }
static inline bool rt_val_is_func(rt_val v)      { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_FUNC; }
static inline bool rt_val_is_view(rt_val v)      { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_VIEW; }
static inline bool rt_val_is_range(rt_val v)     { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_RANGE; }
static inline bool rt_val_is_bound(rt_val v)     { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_BOUND; }
static inline bool rt_val_is_set(rt_val v)       { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_SET; }
static inline bool rt_val_is_big(rt_val v)       { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_BIG; }
static inline bool rt_val_is_bytes(rt_val v)     { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_BYTES; }
static inline bool rt_val_is_bytearray(rt_val v) { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_BYTEARRAY; }
static inline bool rt_val_is_memview(rt_val v)   { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_MEMVIEW; }
static inline bool rt_val_is_complex(rt_val v)   { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_COMPLEX; }
static inline bool rt_val_is_pyobj(rt_val v)     { return (v.bits & RT_PTR_TAG_MASK) == RT_TAG_PYOBJ; }
static inline bool rt_val_both_int(rt_val a, rt_val b) { return ((a.bits | b.bits) >> 48) == 0u; }
static inline bool rt_val_all_int3(rt_val a, rt_val b, rt_val c) { return ((a.bits | b.bits | c.bits) >> 48) == 0u; }

/* Unchecked fast accessors (caller has verified the tag). rt_val_i48 works for both RT_T_INT and RT_T_BOOL (0/1). */
static inline rt_int rt_val_i48(rt_val v)
{
    uint64_t u = (v.bits & RT_INT48_MASK) ^ RT_INT48_SIGN;
    return rt_wrap(u - RT_INT48_SIGN);
}
static inline rt_int rt_val_i64(rt_val v)
{
    return rt_val_is_big(v) ? rt_big_to_i64_unchecked(v) : rt_val_i48(v);
}
static inline rt_float rt_val_flt(rt_val v)
{
    uint64_t u = v.bits - RT_DBL_OFFSET;
    rt_float f;
    memcpy(&f, &u, sizeof f);
    return f;
}
static inline rt_bool rt_val_bval(rt_val v)             { return (v.bits & 1u) != 0u; }
static inline const rt_str *rt_val_str_ptr(rt_val v)    { return (const rt_str *)rt_val_ptr(v); }
static inline rt_list *rt_val_list_ptr(rt_val v)        { return (rt_list *)rt_val_ptr(v); }
static inline rt_dict *rt_val_dict_ptr(rt_val v)        { return (rt_dict *)rt_val_ptr(v); }
static inline rt_tuple *rt_val_tuple_ptr(rt_val v)      { return (rt_tuple *)rt_val_ptr(v); }
static inline rt_obj *rt_val_obj_ptr(rt_val v)          { return (rt_obj *)rt_val_ptr(v); }
static inline rt_class *rt_val_class_ptr(rt_val v)      { return (rt_class *)rt_val_ptr(v); }
static inline rt_func *rt_val_func_ptr(rt_val v)        { return (rt_func *)rt_val_ptr(v); }
static inline rt_view *rt_val_view_ptr(rt_val v)        { return (rt_view *)rt_val_ptr(v); }
static inline rt_range *rt_val_range_ptr(rt_val v)      { return (rt_range *)rt_val_ptr(v); }
static inline rt_bound *rt_val_bound_ptr(rt_val v)      { return (rt_bound *)rt_val_ptr(v); }
static inline rt_set *rt_val_set_ptr(rt_val v)          { return (rt_set *)rt_val_ptr(v); }
static inline rt_big *rt_val_big_ptr(rt_val v)          { return (rt_big *)rt_val_ptr(v); }
static inline rt_bytes *rt_val_bytes_ptr(rt_val v)      { return (rt_bytes *)rt_val_ptr(v); }
static inline rt_complex *rt_val_complex_ptr(rt_val v)  { return (rt_complex *)rt_val_ptr(v); }
static inline rt_pyobj *rt_val_pyobj_ptr(rt_val v)      { return (rt_pyobj *)rt_val_ptr(v); }

static inline rt_val rt_val_ptr_make(uint64_t tag_bits, const void *p)
{
    rt_val v;
    v.bits = tag_bits | (uint64_t)(uintptr_t)p;
    return v;
}
static inline rt_val rt_val_none(void)       { rt_val v; v.bits = RT_VAL_NONE_BITS; return v; }
static inline rt_val rt_val_set_null(void)   { rt_val v; v.bits = RT_VAL_SET_NULL_BITS; return v; }
static inline rt_val rt_val_dummy(void)      { rt_val v; v.bits = RT_VAL_DUMMY_BITS; return v; }
static inline rt_val rt_val_bool(rt_bool b)  { rt_val v; v.bits = RT_VAL_FALSE_BITS | (uint64_t)(b ? 1u : 0u); return v; }
static inline rt_val rt_val_int_inline(rt_int i) { rt_val v; v.bits = (uint64_t)i & RT_INT48_MASK; return v; }
static inline rt_val rt_val_int(rt_int i)    { return rt_int_fits_i48(i) ? rt_val_int_inline(i) : rt_big_from_i64(i); }
static inline rt_val rt_val_float(rt_float f)
{
    uint64_t u;
    memcpy(&u, &f, sizeof u);
    if ((u & UINT64_C(0x7FFFFFFFFFFFFFFF)) > UINT64_C(0x7FF0000000000000)) {
        u = (u & UINT64_C(0x8000000000000000)) | UINT64_C(0x7FF8000000000000);
    }
    rt_val v;
    v.bits = u + RT_DBL_OFFSET;
    return v;
}
static inline rt_val rt_val_str_ptr_val(const rt_str *s)  { return rt_val_ptr_make(RT_TAG_STR, s); }
static inline rt_val rt_val_str_box(const rt_str_box *b)  { return rt_val_ptr_make(RT_TAG_STR, &b->s); }
static inline rt_val rt_val_list(rt_list *l)              { return rt_val_ptr_make(RT_TAG_LIST, l); }
static inline rt_val rt_val_dict(rt_dict *d)              { return rt_val_ptr_make(RT_TAG_DICT, d); }
static inline rt_val rt_val_tuple(rt_tuple *t)            { return rt_val_ptr_make(RT_TAG_TUPLE, t); }
static inline rt_val rt_val_obj(rt_obj *o)                { return rt_val_ptr_make(RT_TAG_OBJ, o); }

/* ---------- per-thread runtime execution state (free-threaded, no GIL) ---------- */
typedef struct { char *p; size_t len, cap; } rt_sbuf_scratch;
struct rt_try;
typedef struct rt_exc_link { rt_val handled; struct rt_exc_link *prev; } rt_exc_link;
typedef struct rt_thread_state {
    int depth;
    int nest;
    uintptr_t stack_floor;
    struct rt_try *try_top;
    rt_val cur_exc;
    rt_val handled;
    rt_exc_link *exc_chain;
    int unpack_mode;
    int repr_len;
    rt_sbuf_scratch sb;
    bool aug_on;
    rt_val aug_a;
    rt_val aug_b;
    const void **repr_stack;
    int repr_cap;
    int in_memory_error;
    int uncaught_busy;
    rt_val cls_ns_stack[64];
    int cls_ns_top;
    const char *mod_frame_stack[256];
    int mod_frame_top;
    rt_val attr_err_obj;
    bool has_attr_err_obj;
    const char *stack_what;
    const char *sc_p;
    int64_t sc_len;
    int64_t sc_ncp;
    rt_val ctx_current;
    rt_val local_dict;
    rt_val pending_exc;
    void *held_locks[64];
    int held_locks_n;
    int64_t ident;
    int64_t native_id;
    int is_main;
    int registered;
    uintptr_t stack_base;
    uintptr_t stack_top;
    rt_atomic_int gc_state;   /* 0 = running, 1 = safe/detached */
    jmp_buf gc_regs;
    uintptr_t gc_sp;
    int gc_in_finalizer;
    struct rt_thread_state *next;
    struct rt_thread_state *prev;
    void *gc_mcache;
} rt_thread_state;

extern rt_thread_state rt_main_tls;
extern _Thread_local rt_thread_state *rt_tls_slot;
rt_thread_state *rt_tls_cur(void);
static inline rt_thread_state *rt_tls_get(void)
{
    if (!rt_mt_is_active()) return &rt_main_tls;
    rt_thread_state *ts = rt_tls_slot;
    return ts ? ts : &rt_main_tls;
}

#define rt_stack_floor (rt_tls_get()->stack_floor)
#define rt_try_top     (rt_tls_get()->try_top)
#define rt_cur_exc     (rt_tls_get()->cur_exc)
#define rt_handled     (rt_tls_get()->handled)
#define rt_unpack_mode (rt_tls_get()->unpack_mode)

static inline void rt_mod_frame_push(const char *m)
{
    rt_thread_state *ts = rt_tls_get();
    if (ts->mod_frame_top < 256) ts->mod_frame_stack[ts->mod_frame_top] = m;
    ts->mod_frame_top++;
}

static inline void rt_mod_frame_pop(void)
{
    rt_thread_state *ts = rt_tls_get();
    if (ts->mod_frame_top > 0) ts->mod_frame_top--;
}

static inline rt_val rt_active_exc(void)
{
    rt_thread_state *ts = rt_tls_get();
    if (rt_val_is_obj(ts->handled)) return ts->handled;
    for (rt_exc_link *l = ts->exc_chain; l; l = l->prev) {
        if (rt_val_is_obj(l->handled)) return l->handled;
    }
    return rt_val_none();
}

void rt_enter_mt(void);
void rt_leave_mt(void);
#ifdef RT_SINGLE_THREADED
static inline void rt_enter(void)
{
    char probe;                                 /* the address of a local stands in for the stack pointer */
    if (++rt_main_tls.depth > RT_RECURSION_LIMIT) rt_recursion_fail();
    /* a function with a huge frame must raise RecursionError, not overflow the C stack */
    if ((uintptr_t)&probe < rt_main_tls.stack_floor) rt_recursion_fail();
}
static inline void rt_leave(void)
{
    --rt_main_tls.depth;
}
#else
static inline void rt_enter(void) { rt_enter_mt(); }
static inline void rt_leave(void) { rt_leave_mt(); }
#endif
static inline void rt_nest_enter(void)
{
    char probe;
    rt_thread_state *ts = rt_tls_get();
    if (++ts->nest > RT_NEST_LIMIT || (uintptr_t)&probe < ts->stack_floor) rt_recursion_fail();
}
static inline void rt_nest_leave(void) { --rt_tls_get()->nest; }
static inline rt_val rt_val_class(rt_class *c)            { return rt_val_ptr_make(RT_TAG_CLASS, c); }
static inline rt_val rt_val_func(rt_func *f)              { return rt_val_ptr_make(RT_TAG_FUNC, f); }
static inline rt_val rt_val_view(rt_view *w)              { return rt_val_ptr_make(RT_TAG_VIEW, w); }
static inline rt_val rt_val_range_ptr_val(rt_range *r)    { return rt_val_ptr_make(RT_TAG_RANGE, r); }
static inline rt_val rt_val_bound(rt_bound *m)            { return rt_val_ptr_make(RT_TAG_BOUND, m); }
static inline rt_val rt_val_set(rt_set *s)                { return rt_val_ptr_make(RT_TAG_SET, s); }
static inline rt_val rt_val_big(rt_big *bg)               { return rt_val_ptr_make(RT_TAG_BIG, bg); }
static inline rt_val rt_val_bytes_val(rt_bytes *by)       { return rt_val_ptr_make(RT_TAG_BYTES, by); }
static inline rt_val rt_val_bytearray_val(rt_bytes *by)   { return rt_val_ptr_make(RT_TAG_BYTEARRAY, by); }
static inline rt_val rt_val_memview_val(rt_bytes *by)     { return rt_val_ptr_make(RT_TAG_MEMVIEW, by); }
static inline rt_val rt_val_bytes_tagged(int tag, rt_bytes *by)
{
    uint64_t tb = tag == RT_T_BYTES ? RT_TAG_BYTES : tag == RT_T_BYTEARRAY ? RT_TAG_BYTEARRAY : RT_TAG_MEMVIEW;
    return rt_val_ptr_make(tb, by);
}
static inline rt_val rt_val_complex_val(rt_complex *cx)   { return rt_val_ptr_make(RT_TAG_COMPLEX, cx); }
static inline rt_val rt_val_pyobj_val(rt_pyobj *py)       { return rt_val_ptr_make(RT_TAG_PYOBJ, py); }
struct rt_complex { double re, im; };
typedef rt_val rt_num;           /* every rt_num_* function and the RT_NUM_* macros keep working unchanged */
struct rt_bytes { int64_t len, cap; unsigned char *p; int ro; int64_t stride; int exports; struct rt_bytes *owner; char fmt; int itemsize; };   /* one struct for bytes, bytearray and memoryview (runtime/rt_bytes.inc); p[len] is always 0; stride: a memoryview only (element i is p[i * stride]; may be negative), not set for bytes and bytearray; exports/owner track exported memoryviews on a bytearray; fmt/itemsize: memoryview format (0 => 'B', 1) */

#define RT_LIST_EMPTY 0   /* empty list, no element array allocated yet */
#define RT_LIST_INT   1   /* unboxed int64_t array in u.i: every element is a plain int64_t (never bool, never >64-bit big int) */
#define RT_LIST_VAL   2   /* boxed rt_val array in u.v */
struct rt_list { int64_t len, cap; uint8_t kind; union { rt_val *v; rt_int *i; } u; };
struct rt_tuple { int64_t len; int64_t py_hash; rt_val items[]; };
typedef struct { rt_val key, value; int64_t hash; } rt_dict_entry;
_Static_assert(sizeof(rt_dict_entry) == 24, "rt_dict_entry must be 24 bytes");     /* key.tag == RT_T_DUMMY: deleted */
struct rt_dict { int64_t len, nent, cap, mask; rt_dict_entry *ent; int32_t *idx; int keykind; int proxy; };   /* insertion ordered compact table; keykind: 0 no key yet, 1 all str keys, 2 general (mirrors CPython's resize on the switch); proxy: the read-only view of a class namespace (a mappingproxy): rt_dict_set and rt_dict_delete refuse, the runtime itself changes it through dict_set_raw */
#define RT_VIEW_KEYS 0
#define RT_VIEW_VALUES 1
#define RT_VIEW_ITEMS 2
struct rt_view { rt_dict *d; int kind; };
struct rt_range { rt_int start, stop, step; uint64_t len; rt_val *big; };   /* big: NULL, or { start, stop, step } as ints of any size when one of them is outside int64 or the range has more than 2**63 - 1 items (len is then 2**64 - 1 when the true length is larger); every operation computes with big[] in ints of any size */
/* set / frozenset: a replica of CPython's setobject.c (open addressing with 9 linear probes, perturb shift 5, dummies, the same resize
 * policy), so that iteration order, repr and pop() match python3 for every hashable key whose hash CPython computes deterministically
 * (docs/DESIGN.md, sets). An unused slot has key.tag == RT_SET_NULL and hash 0, a deleted one key.tag == RT_T_DUMMY and hash -1. */
typedef struct { rt_val key; int64_t hash; } rt_set_entry;
_Static_assert(sizeof(rt_set_entry) == 16, "rt_set_entry must be 16 bytes");
struct rt_set { int64_t fill, used, mask; rt_set_entry *table; int64_t hash; int64_t finger; int frozen; };

/* ======================= classes, instances, function values: DATA LAYOUT CONTRACT (milestone 2, round 2) =======================
 * Everything below is meant to be written as STATIC INITIALISERS by generated code, so the runtime fills in what needs run-time
 * identity lazily (interned names). Always give EVERY member of these structs (use the RT_FIELD / RT_SLOT / RT_CATTR macros and,
 * for rt_class, all eleven members or designated initialisers) so that -Wextra -Wmissing-field-initializers stays quiet.
 *
 * Names. rt_name is an interned name: equal names are the SAME pointer (compare with ==). rt_name_c("x") / rt_name_intern(str)
 * give it; cache it in a `static const rt_name *` if a statement runs often. Name ids are small dense integers (rt_name.id).
 *
 * Instance. The generated struct starts with the header and then holds one rt_val per field, then (optionally) one uint8_t
 * present flag per deletable / outside-assigned field:
 *     struct cls_Point { rt_obj hdr; rt_val x; rt_val y; uint8_t x_present; ... };
 * rt_obj_new(&cls_Point_desc, sizeof(struct cls_Point)) returns the ZEROED struct with hdr.cls set (all present flags 0, every
 * rt_val zero bits = int 0, so a field is only meaningful once it is stored). The emitter reads and writes fields directly; when a
 * field has a present flag it stores the flag with the value and tests it before a read. Reading an absent field is the emitter's
 * job to report with rt_attr_fail_obj(cls, "x"). hdr.extra is the per-instance table of non-field names (a.show = f): NULL until
 * the first setattr of a non-field name; never touch it directly, use rt_val_setattr / rt_obj_extra_get.
 *
 * Class descriptor (one static per class; the emitter writes it, the runtime reads and mutates it):
 *     static rt_field cls_Point_fields[] = { RT_FIELD("x", offsetof(struct cls_Point, x), offsetof(struct cls_Point, x_present)),
 *                                            RT_FIELD("y", offsetof(struct cls_Point, y), -1) };      // -1: always present
 *     static rt_slot  cls_Point_slots[]  = { RT_SLOT("__init__"), RT_SLOT("norm") };                  // every method, in method order
 *     static rt_class cls_Point_desc = { "Point", cls_Point_fields, 2, cls_Point_slots, 2, NULL, 0, sizeof(struct cls_Point), NULL, NULL, 0 };
 * The member order of rt_class is fixed: name, fields, nfields, slots, nslots, cattrs, ncattrs, size, construct, extra, ready.
 * A table that is empty is NULL with count 0 (C has no zero length arrays).
 *   fields: the instance fields (name, byte offset of the rt_val, byte offset of the uint8_t present flag or -1).
 *   slots:  ALL methods of the class, one entry per method name, fn = an RT_T_FUNC value (a rt_func whose fn is the thunk
 *           `rt_val thunk(rt_val *args, int64_t nargs)` with args[0] = the receiver). The emitter sets `fn` and `set = 1` when the class
 *           statement executes (rt_class_define does it: see below), and writes a new function into `fn` for Dog.speak = f; a name that
 *           is only ever added from outside has set = 0 until the assignment. Calls through a slot are rt_obj_call_slot.
 *   cattrs: class attributes that are not methods (Config.debug = ...): value + present flag, read through the instance when the
 *           instance has no such field.
 *   size:   sizeof(struct cls_X) (0 means just the rt_obj header).
 *   construct: optional hook `rt_val (*)(rt_val *args, int64_t n)` run by rt_val_call on the class value (it must allocate with rt_obj_new
 *           and run __init__ itself). NULL: the runtime allocates an instance, runs the slot "__init__" with the arguments if the class
 *           has one (CPython's TypeError texts for a wrong count: `C() takes no arguments`, `C.__init__() missing 1 required positional
 *           argument: 'y'`, `C.__init__() takes 3 positional arguments but 4 were given`; the rt_func name of __init__ must be
 *           "C.__init__"), and raises `TypeError: __init__() should return None, not 'int'` when it returns a non-None.
 *   extra, ready: private to the runtime (initialise with NULL, 0).
 * Lookup order for o.name (CPython): the instance extra table; the instance field (when present); the class slot (when set); the class
 * cattr (when present); the class extra table; else AttributeError. A function found on the class (slot or cattr) is returned BOUND
 * (RT_T_BOUND); a function found on the instance (extra table or a field value) is returned as it is (not bound), as in CPython.
 * For a class value C.name: slot (set, returned as the plain function), cattr (present), class extra table, `__name__`/`__qualname__`/
 * `__module__`, else `AttributeError: type object 'C' has no attribute 'name'`. A field name is NOT visible on the class.
 */
/* Well-known pre-interned attribute/dunder name IDs (rt_name.wk; 0 = ordinary name). */
enum {
    RT_WK_NONE = 0,
    RT_WK_SET,                /* __set__ */
    RT_WK_DELETE,             /* __delete__ */
    RT_WK_GET,                /* __get__ */
    RT_WK_DICT,               /* __dict__ */
    RT_WK_CLASS,              /* __class__ */
    RT_WK_GETATTR,            /* __getattr__ */
    RT_WK_GETATTRIBUTE,       /* __getattribute__ */
    RT_WK_SETATTR,            /* __setattr__ */
    RT_WK_DELATTR,            /* __delattr__ */
    RT_WK_HASH,               /* __hash__ */
    RT_WK_EQ,                 /* __eq__ */
    RT_WK_NE,                 /* __ne__ */
    RT_WK_LT,                 /* __lt__ */
    RT_WK_LE,                 /* __le__ */
    RT_WK_GT,                 /* __gt__ */
    RT_WK_GE,                 /* __ge__ */
    RT_WK_CALL,               /* __call__ */
    RT_WK_INIT,               /* __init__ */
    RT_WK_NEW,                /* __new__ */
    RT_WK_DEL,                /* __del__ */
    RT_WK_SLOTS,              /* __slots__ */
    RT_WK_MRO,                /* __mro__ */
    RT_WK_BASES,              /* __bases__ */
    RT_WK_NAME,               /* __name__ */
    RT_WK_QUALNAME,           /* __qualname__ */
    RT_WK_MODULE,             /* __module__ */
    RT_WK_DOC,                /* __doc__ */
    RT_WK_ANNOTATIONS,        /* __annotations__ */
    RT_WK_PREPARE,            /* __prepare__ */
    RT_WK_SUBCLASSHOOK,       /* __subclasshook__ */
    RT_WK_INIT_SUBCLASS,      /* __init_subclass__ */
    RT_WK_CLASS_GETITEM,      /* __class_getitem__ */
    RT_WK_SET_NAME,           /* __set_name__ */
    RT_WK_ITER,               /* __iter__ */
    RT_WK_NEXT,               /* __next__ */
    RT_WK_GETITEM,            /* __getitem__ */
    RT_WK_MISSING,            /* __missing__ */
    RT_WK_LEN,                /* __len__ */
    RT_WK_REPR,               /* __repr__ */
    RT_WK_STR,                /* __str__ */
    RT_WK_FORMAT,             /* __format__ */
    RT_WK_REDUCE,             /* __reduce__ */
    RT_WK_REDUCE_EX,          /* __reduce_ex__ */
    RT_WK_DIR,                /* __dir__ */
    RT_WK_GETSTATE,           /* __getstate__ */
    RT_WK_SIZEOF,             /* __sizeof__ */
    RT_WK_ISABSTRACTMETHOD,   /* __isabstractmethod__ */
    RT_WK_SELF,               /* __self__ */
    RT_WK_FUNC,               /* __func__ */
    RT_WK_THISCLASS,          /* __thisclass__ */
    RT_WK_SELF_CLASS,         /* __self_class__ */
    RT_WK_DEFAULTS,           /* __defaults__ */
    RT_WK_CODE,               /* __code__ */
    RT_WK_WEAKREF,            /* __weakref__ */
    RT_WK_MATCH_ARGS,         /* __match_args__ */
    RT_WK_MRO_METHOD,         /* mro */
    RT_WK_FROMKEYS,           /* fromkeys */
    RT_WK_MAKETRANS,          /* maketrans */
    RT_WK_FROM_BYTES,         /* from_bytes */
    RT_WK_FROMHEX,            /* fromhex */
    RT_WK_INSTANCECHECK,      /* __instancecheck__ */
    RT_WK_SUBCLASSCHECK,      /* __subclasscheck__ */
    RT_WK_INDEX,              /* __index__ */
    RT_WK_BOOL,               /* __bool__ */
    RT_WK_INT,                /* __int__ */
    RT_WK_FLOAT,              /* __float__ */
    RT_WK_BYTES,              /* __bytes__ */
    RT_WK_SETITEM,            /* __setitem__ */
    RT_WK_DELITEM,            /* __delitem__ */
    RT_WK_CONTAINS,           /* __contains__ */
    RT_WK_REVERSED,           /* __reversed__ */
    RT_WK_ADD,                /* __add__ */
    RT_WK_RADD,               /* __radd__ */
    RT_WK_IADD,               /* __iadd__ */
    RT_WK_SUB,                /* __sub__ */
    RT_WK_RSUB,               /* __rsub__ */
    RT_WK_MUL,                /* __mul__ */
    RT_WK_RMUL,               /* __rmul__ */
    RT_WK_TRUEDIV,            /* __truediv__ */
    RT_WK_RTRUEDIV,           /* __rtruediv__ */
    RT_WK_FLOORDIV,           /* __floordiv__ */
    RT_WK_RFLOORDIV,          /* __rfloordiv__ */
    RT_WK_MOD,                /* __mod__ */
    RT_WK_RMOD,               /* __rmod__ */
    RT_WK_DIVMOD,             /* __divmod__ */
    RT_WK_RDIVMOD,            /* __rdivmod__ */
    RT_WK_POW,                /* __pow__ */
    RT_WK_RPOW,               /* __rpow__ */
    RT_WK_LSHIFT,             /* __lshift__ */
    RT_WK_RLSHIFT,            /* __rlshift__ */
    RT_WK_RSHIFT,             /* __rshift__ */
    RT_WK_RRSHIFT,            /* __rrshift__ */
    RT_WK_AND,                /* __and__ */
    RT_WK_RAND,               /* __rand__ */
    RT_WK_OR,                 /* __or__ */
    RT_WK_ROR,                /* __ror__ */
    RT_WK_XOR,                /* __xor__ */
    RT_WK_RXOR,               /* __rxor__ */
    RT_WK_MATMUL,             /* __matmul__ */
    RT_WK_RMATMUL,            /* __rmatmul__ */
    RT_WK_IMATMUL,            /* __imatmul__ */
    RT_WK_NEG,                /* __neg__ */
    RT_WK_POS,                /* __pos__ */
    RT_WK_INVERT,             /* __invert__ */
    RT_WK_ABS,                /* __abs__ */
    RT_WK_KEYS,               /* keys */
    RT_WK_SORT,               /* sort */
    RT_WK_UPDATE,             /* update */
    RT_WK_COUNT
};
#define RT_NMF_DUNDER           1u   /* starts and ends with "__" (len >= 4) */
#define RT_NMF_CLS_TAIL         2u   /* class_find tail attribute (__name__, __qualname__, __class__, __dict__, __doc__, __module__, __bases__, __mro__, mro) */
#define RT_NMF_CLS_BUILTIN      4u   /* cls_builtin_attr candidate */
#define RT_NMF_BUILTIN_CLS_ATTR 8u   /* rt_builtin_class_attr candidate (from_bytes, fromhex, maketrans) */
typedef struct rt_name {
    union {
        rt_str_box box;
        struct {
            rt_str s;
            int64_t py_hash;                                            /* cached str_py_hash(s) (CPython SipHash-1-3) */
        };
    };
    int64_t id;
    int64_t dict_hash;                                                  /* cached mix64((uint64_t)py_hash), matches dict_key_hash */
    uint32_t flags;                                                     /* RT_NMF_* classification bits */
    uint16_t wk;                                                        /* RT_WK_* enum id (0 = ordinary name) */
    uint16_t bm;                                                        /* RT_BM_* builtin method/attr/dunder id (0 = none) */
} rt_name;                                                              /* interned: s.p is NUL terminated */
typedef struct rt_field { const char *name; int32_t offset; int32_t present_offset; const rt_name *id; } rt_field;
typedef struct rt_slot { const char *name; rt_val fn; uint8_t set; uint8_t shadow; const rt_name *id; rt_func *init_fn; } rt_slot;
typedef struct rt_cattr { const char *name; rt_val value; uint8_t present; const rt_name *id; rt_func *init_fn; } rt_cattr;
#define RT_FIELD(name, off, present_off) { (name), (int32_t)(off), (int32_t)(present_off), NULL }
#define RT_SLOT(name) { (name), RT_VAL_NONE_INIT, 0, 0, NULL, NULL }
#define RT_SLOT_FN(name_str, fobj) { .name = (name_str), .fn = RT_VAL_NONE_INIT, .set = 1, .init_fn = &(fobj) }
#define RT_CATTR(name) { (name), RT_VAL_NONE_INIT, 0, NULL, NULL }
#define RT_CATTR_FN(name_str, fobj) { .name = (name_str), .value = RT_VAL_NONE_INIT, .present = 1, .init_fn = &(fobj) }
struct rt_class {
    const char *name;                                                   /* the first member and its meaning are unchanged */
    rt_field *fields; int32_t nfields;
    rt_slot *slots; int32_t nslots;
    rt_cattr *cattrs; int32_t ncattrs;
    size_t size;
    rt_val (*construct)(rt_val *args, int64_t n);
    void *extra;                                                        /* private: names added to the class at run time */
    int ready;                                                          /* private */
    rt_class *const *bases; int32_t nbases;                             /* the base classes in source order (NULL, 0: none); attributes are looked up along `mro` */
    rt_class **mro; int32_t nmro;                                       /* private: the C3 method resolution order, computed by class_ready (starts with the class itself) */
    int is_exc;                                                         /* private: BaseException is in the mro */
    rt_class *meta;                                                     /* private: the metaclass of a class created at run time (NULL: type) */
    const char *qual;                                                   /* private: its __qualname__ (NULL: the name) */
};
#define RT_CLS_READY 1
#define RT_CLS_HAS_DEL 2
#define RT_CLS_BUILTIN 4
#define RT_CLS_HAS_GETATTRIBUTE 8
#define RT_CLS_HAS_FIELDS 16
#define RT_CLS_MODULE 64
#define RT_CLS_PL_READY 32
#define RT_CLS_HAS_GETATTR (1 << 16)
#define RT_CLS_HAS_SETATTR (1 << 17)
#define RT_CLS_GC_DIRTY (1 << 18)
#define RT_CLS_GC_EXACT (1 << 19)
/* bits 8..11 are reserved for pl_base_kind (PLK_*, 0..11); bits 12..15 hold RT_CLS_GC_PTRS */
#define RT_CLS_GC_PTRS_SHIFT 12
#define RT_CLS_GC_PTRS_MASK 0xFu
#define RT_CLS_GC_PTRS(n) (((int)((n) & RT_CLS_GC_PTRS_MASK)) << RT_CLS_GC_PTRS_SHIFT)
#define RT_CLS_GC_VALS_SHIFT 20
#define RT_CLS_GC_VALS_MASK 0xFFu
#define RT_CLS_GC_VALS(n) (((int)((n) & RT_CLS_GC_VALS_MASK)) << RT_CLS_GC_VALS_SHIFT)
#define RT_CLS_GC_STATIC (1 << 28)
struct rt_obj { rt_class *cls; void *extra; };                         /* generated instance structs start with an rt_obj */
/* A function value. fn is the thunk of the dynamic calling convention (args are boxed rt_val). name is the __qualname__ ("f",
 * "Dog.speak", "<lambda>"). nparams counts the receiver of a method; nparams < 0 means "any number of arguments, no check" (builtin
 * method values). The last ndefaults parameters have the values in defaults[0..ndefaults-1]. pnames (optional, NULL when absent)
 * lists the nparams parameter names, used for CPython's `missing 1 required positional argument: 'y'`. New members are appended. */
/* sig: NULL for an ordinary function. Else the function has *args, **kwargs, keyword-only or positional-only parameters, and the thunk gets one
 * slot per parameter (positional, keyword-only, *args tuple, **kwargs dict): runtime/rt_sig.inc. */
typedef struct rt_sig {
    int32_t nposonly, nkwonly, varargs, varkw;
    const uint8_t *kwhasdef;
    /* optional: a native function that binds its own arguments (CPython's Argument Clinic texts); it returns the slots the thunk gets */
    rt_val *(*bind)(const rt_func *fn, rt_val *pos, int64_t npos, const char *const *kn, rt_val *kv, int64_t nkw, int64_t *out_n);
    /* kwhasdef[i] == 2: the default of that keyword-only parameter was evaluated where a closure was made (rt_closure_new), and kwvals[i] holds it
     * (RT_T_DUMMY for the others); bind_sig puts it in the slot of a keyword-only parameter that the call did not pass */
    const rt_val *kwvals;
} rt_sig;
#define RT_FUNC_NOBIND 2
typedef void (*rt_fn_ptr)(void);
struct rt_func { rt_val (*fn)(rt_val *args, int64_t nargs); const char *name; int64_t nparams, ndefaults; rt_val *defaults; const char *const *pnames; rt_val env; int has_env; const rt_sig *sig; int32_t co_flags; const char *pnames_packed; uint8_t call_kind; };
struct rt_bound { rt_val self; rt_val fn; };                           /* o.m as a value; calling it calls fn with self prepended */
#define RT_IT_BYTES 32              /* bytes / bytearray / memoryview: u.by, pos = the next index (live for a bytearray) */

#define RT_IT_DONE 0
#define RT_IT_LIST 1
#define RT_IT_TUPLE 2
#define RT_IT_STR 3
#define RT_IT_KEYS 4
#define RT_IT_VALUES 5
#define RT_IT_ITEMS 6
#define RT_IT_RANGE 7
#define RT_IT_ENUM 8                /* enumerate(inner, start): sub[0] = inner, start = first index, pos = items yielded */
#define RT_IT_ZIP 9                 /* zip(...): n iterators in sub[0..n-1] */
#define RT_IT_REV_LIST 10           /* reversed(list), also the characters of a str: pos = the next index */
#define RT_IT_REV_TUPLE 11
#define RT_IT_REV_RANGE 12          /* reversed(range): start, step, n; pos counts the items yielded */
#define RT_IT_REV_DICT 13           /* reversed(dict) and reversed(dict view): step = RT_VIEW_KEYS / VALUES / ITEMS */
#define RT_IT_RANGE_BIG 14          /* a range with a bound or step beyond int64, or its reverse: u.bs = { start, step }, n = items (saturated), pos = items yielded */
#define RT_IT_SET 30                /* set / frozenset: pos = next table slot, used = the size when the iterator was made */
#define RT_IT_OBJ 31                /* an instance with __next__: u.o */
#define RT_IT_PYOBJ 33              /* a bridged CPython iterator: u.py */
typedef struct rt_iter {            /* by value; the fields are private to the runtime */
    int kind;
    int64_t pos, n, used;
    union { rt_list *l; rt_tuple *t; rt_dict *d; rt_str s; rt_set *st; rt_obj *o; rt_bytes *by; rt_val *bs; rt_pyobj *py; } u;
    rt_int start, step;
    struct rt_iter *sub;            /* nested iterators of an enumerate / zip */
} rt_iter;

/* ---------- bytes, bytearray, memoryview (runtime/rt_bytes.inc) ----------
 * bytes is immutable, bytearray grows in place, a memoryview shares the bytes of its source (ro: read-only). Equality, ordering and hashing follow
 * CPython (hash(b'..') is siphash13 with the zero key, so a set of bytes iterates in python3's order under PYTHONHASHSEED=0). Errors are CPython's
 * texts. Codecs: utf-8, ascii and latin-1 with the error handlers strict, ignore, replace, backslashreplace, xmlcharrefreplace, surrogateescape. */
#define RT_BYTES_P(v) ((((v).bits & RT_PTR_TAG_MASK) - RT_TAG_BYTES) <= 1u)
#define RT_BYTESLIKE_P(v) ((((v).bits & RT_PTR_TAG_MASK) - RT_TAG_BYTES) <= 2u)
extern rt_class rt_type_bytes, rt_type_bytearray, rt_type_memoryview;      /* the builtin types as class values */
extern rt_class rt_type_property, rt_type_classmethod, rt_type_staticmethod;   /* runtime/rt_descr.inc */
rt_val rt_bytes_from(const void *p, int64_t n);                          /* a new bytes (copies) */
rt_val rt_bytearray_from(const void *p, int64_t n);                      /* a new bytearray (copies) */
rt_val rt_bytes_lit(const char *p, int64_t n);                           /* the bytes literal at p (not copied; the same literal gives the same object) */
rt_val rt_bytes_new_call(int tag, rt_val *args, int64_t n);              /* bytes(...) (tag RT_T_BYTES) / bytearray(...) (RT_T_BYTEARRAY) */
rt_val rt_memoryview_new(rt_val *args, int64_t n);                       /* memoryview(x) */
rt_val rt_bytes_add(rt_val a, rt_val b);                                 /* a + b: TypeError: can't concat str to bytes */
rt_val rt_bytearray_iadd(rt_val a, rt_val b);                            /* a += b for a bytearray: extends in place */
rt_iter rt_bytes_iter(rt_val x);
rt_bool rt_bytes_iter_next(rt_iter *it, rt_val *out);
rt_val rt_str_encode(rt_str s, rt_val *args, int64_t nargs);             /* s.encode(encoding='utf-8', errors='strict'); a None argument is the default */
rt_val rt_bytes_decode_val(rt_val b, rt_val *args, int64_t nargs);       /* str(b, encoding, errors) */
rt_val rt_int_to_bytes(rt_val self, rt_val *args, int64_t nargs);        /* int.to_bytes(length=1, byteorder='big', signed=False) (int64 values; F13 widens it) */
bool rt_builtin_class_attr(rt_class *c, const rt_name *n, rt_val *out);  /* int.from_bytes, bytes.fromhex, bytes.maketrans, bytearray.fromhex */
#define RT_NUM_FLOAT 1
#define RT_NUM_BOOL 2                       /* a bool kept as a bool (value in v.i); arithmetic treats it as int */
static inline rt_num rt_num_int(rt_int i) { return rt_val_int(i); }
static inline rt_num rt_num_bool(rt_bool b) { return rt_val_bool(b); }
static inline rt_num rt_num_float(rt_float f) { return rt_val_float(f); }
double rt_big_to_double(rt_val);                                         /* runtime/rt_big.inc: OverflowError when too large */
static inline rt_float rt_num_to_float(rt_num n) { return rt_val_is_float(n) ? rt_val_flt(n) : rt_val_is_big(n) ? rt_big_to_double(n) : (rt_float)rt_val_i48(n); }
static inline rt_bool rt_num_truthy(rt_num n) { return rt_val_is_float(n) ? rt_val_flt(n) != 0.0 : rt_val_is_big(n) || rt_val_i48(n) != 0; }
rt_num rt_num_add(rt_num, rt_num);  rt_num rt_num_sub(rt_num, rt_num);  rt_num rt_num_mul(rt_num, rt_num);
rt_num rt_num_floordiv(rt_num, rt_num);  rt_num rt_num_mod(rt_num, rt_num);
rt_num rt_num_pow(rt_num, rt_num);          /* int ** negative int is a float, like CPython */
rt_float rt_num_truediv(rt_num, rt_num);
rt_num rt_num_neg(rt_num);  rt_num rt_num_abs(rt_num);
rt_num rt_num_and(rt_num, rt_num);  rt_num rt_num_or(rt_num, rt_num);  rt_num rt_num_xor(rt_num, rt_num);  /* bool with bool stays bool, else int */
rt_num rt_num_shl(rt_num, rt_num);  rt_num rt_num_shr(rt_num, rt_num);                                    /* int result; a float operand is a TypeError */
int rt_num_cmp(rt_num, rt_num);             /* exact: -1, 0, 1, or 2 if unordered (NaN) */
rt_str rt_num_to_str(rt_num);  void rt_write_num(rt_num);
rt_int rt_num_to_int(rt_num);               /* float: truncation rules of rt_float_to_int */

/* ================= milestone 2 runtime API =================
 * Error texts follow CPython 3.12+ wording; every failure is rt_fail(`Class`, text), exit 1. Containers hold rt_val elements. */

/* ---------- memory and errors ---------- */
enum {
    RT_GCK_CONSERVATIVE = 0,
    RT_GCK_PTR0         = 1,   /* single GC pointer at offset 0: rt_str_box, rt_view, rt_name */
    RT_GCK_VALS         = 2,
    RT_GCK_TUPLE        = 3,
    RT_GCK_LIST         = 4,
    RT_GCK_DICT         = 5,
    RT_GCK_DICT_ENT     = 6,
    RT_GCK_SET          = 7,
    RT_GCK_SET_ENT      = 8,
    RT_GCK_NTAB         = 9,
    RT_GCK_NTAB_ENT     = 10,
    RT_GCK_OBJ_PLAIN    = 11,
    RT_GCK_FUNC         = 12,
    RT_GCK_IMMUTABLE    = 13,  /* conservatively scanned when young/major; skipped in minor unless card-dirtied */
    RT_GCK_BYTES        = 14,
    RT_GCK_PTRS         = 15   /* exact array of raw GC pointers (name_tab, fattrs, MRO) */
};
void *rt_alloc(size_t n);                                               /* GC-managed, 16 byte aligned, zeroed, scannable for pointers */
void *rt_alloc_uninit(size_t n);                                        /* GC-managed, 16 byte aligned, scannable, caller initializes every word before next GC */
void *rt_alloc_kind(size_t n, uint8_t kind);                            /* GC-managed, 16 byte aligned, zeroed, exact-traced by RT_GCK_* kind */
void *rt_alloc_kind_uninit(size_t n, uint8_t kind);                     /* GC-managed, 16 byte aligned, uninitialized, exact-traced by RT_GCK_* kind */
void *rt_alloc_atomic(size_t n);                                        /* GC-managed, 16 byte aligned, contents unspecified, pointer-free */
typedef struct {
    uint8_t atomic;
    uint8_t mark;
    uint8_t kind;
    uint8_t cshift;
    uint8_t on_rem;
    uint8_t _pad[3];
    rt_atomic_u64 wb_skip; /* ~0ULL on young/atomic/conservative large objects; dirty card bitmask on old exact large objects */
} rt_gc_large_wb;
typedef struct {
    uintptr_t flat_base;
    uintptr_t flat_span;
    const uint64_t *old_p0_fbits;
    const rt_atomic_u64 *all_fbits;
    const uint64_t *old_lbits;
    uintptr_t old_lmin;
    uintptr_t old_lspan;
    int active;
} rt_gc_wb_cfg;
extern rt_gc_wb_cfg rt_gc_wb_st;
void rt_gc_wb_slow(const void *addr);
void rt_gc_wb_small_slow(const void *addr);
void rt_gc_wb_large_slow(const void *base, const void *addr, size_t nbytes);
void rt_gc_wb_range_slow(const void *addr, size_t nbytes);
static inline void rt_gc_wb_small(const void *addr)
{
    if (!rt_gc_wb_st.active) return;
    uintptr_t a = (uintptr_t)addr;
    const rt_atomic_u64 *skip = (const rt_atomic_u64 *)(a & ~(uintptr_t)16383u);
    if ((RT_ATOMIC_LOAD_RELAXED(skip) >> ((a & 16383u) >> 8)) & 1u) return;
    rt_gc_wb_small_slow(addr);
}
static inline void rt_gc_wb_buf(const void *base, size_t buf_bytes, const void *addr)
{
    if (!rt_gc_wb_st.active) return;
    uintptr_t a = (uintptr_t)addr;
    if (buf_bytes <= 2048u) {
        const rt_atomic_u64 *skip = (const rt_atomic_u64 *)(a & ~(uintptr_t)16383u);
        if ((RT_ATOMIC_LOAD_RELAXED(skip) >> ((a & 16383u) >> 8)) & 1u) return;
        rt_gc_wb_small_slow(addr);
        return;
    }
    const rt_gc_large_wb *wb = ((const rt_gc_large_wb *)base) - 1;
    uint64_t sk = RT_ATOMIC_LOAD_RELAXED(&wb->wb_skip);
    if (sk == ~0ULL) return;
    unsigned card = (unsigned)((a - (uintptr_t)base) >> wb->cshift);
    if (card > 63u) card = 63u;
    if ((sk >> card) & 1u) return;
    rt_gc_wb_large_slow(base, addr, 1u);
}
static inline void rt_gc_wb_buf_val(const void *base, size_t buf_bytes, const void *addr, rt_val v)
{
    if (rt_gc_wb_st.active && rt_val_is_ptr(v))
        rt_gc_wb_buf(base, buf_bytes, addr);
}
static inline void rt_gc_wb_buf_range(const void *base, size_t buf_bytes, const void *addr, size_t nbytes)
{
    if (!rt_gc_wb_st.active || !nbytes) return;
    uintptr_t a = (uintptr_t)addr;
    if (buf_bytes <= 2048u) {
        const rt_atomic_u64 *skip = (const rt_atomic_u64 *)(a & ~(uintptr_t)16383u);
        size_t p0 = (size_t)(a & 16383u);
        size_t p1 = p0 + nbytes - 1u;
        if (p1 >= 16384u) p1 = 16383u;
        unsigned c0 = (unsigned)(p0 >> 8);
        unsigned c1 = (unsigned)(p1 >> 8);
        uint64_t mask = (~0ULL >> (63u - (c1 - c0))) << c0;
        if ((RT_ATOMIC_LOAD_RELAXED(skip) & mask) == mask) return;
        rt_gc_wb_range_slow(addr, nbytes);
        return;
    }
    const rt_gc_large_wb *wb = ((const rt_gc_large_wb *)base) - 1;
    uint64_t sk = RT_ATOMIC_LOAD_RELAXED(&wb->wb_skip);
    if (sk == ~0ULL) return;
    size_t off0 = (size_t)(a - (uintptr_t)base);
    size_t off1 = off0 + nbytes - 1u;
    unsigned c0 = (unsigned)(off0 >> wb->cshift);
    unsigned c1 = (unsigned)(off1 >> wb->cshift);
    if (c0 > 63u) c0 = 63u;
    if (c1 > 63u) c1 = 63u;
    uint64_t mask = (~0ULL >> (63u - (c1 - c0))) << c0;
    if ((sk & mask) == mask) return;
    rt_gc_wb_large_slow(base, addr, nbytes);
}
static inline void rt_gc_wb(const void *addr)
{
    if (!rt_gc_wb_st.active) return;
    uintptr_t a = (uintptr_t)addr;
    uintptr_t foff = a - rt_gc_wb_st.flat_base;
    if (foff < rt_gc_wb_st.flat_span) {
        size_t pg = (size_t)(foff >> 14);
        size_t wi = pg >> 6;
        uint64_t pb = (uint64_t)1 << (pg & 63u);
        if (rt_gc_wb_st.old_p0_fbits[wi] & pb) {
            const rt_atomic_u64 *skip = (const rt_atomic_u64 *)(a & ~(uintptr_t)16383u);
            if ((RT_ATOMIC_LOAD_RELAXED(skip) >> ((a & 16383u) >> 8)) & 1u) return;
            rt_gc_wb_slow(addr);
            return;
        }
        if (RT_ATOMIC_LOAD_RELAXED(&rt_gc_wb_st.all_fbits[wi]) & pb) return;
    }
    if (a - rt_gc_wb_st.old_lmin < rt_gc_wb_st.old_lspan) {
        if (!rt_gc_wb_st.old_lbits ||
            ((rt_gc_wb_st.old_lbits[((a >> 14) & 4095u) >> 6] >> ((a >> 14) & 63u)) & 1u)) {
            rt_gc_wb_slow(addr);
        }
    }
}
static inline void rt_gc_wb_val(const void *addr, rt_val v)
{
    if (rt_gc_wb_st.active && rt_val_is_ptr(v))
        rt_gc_wb(addr);
}
static inline void rt_gc_wb_range(const void *addr, size_t nbytes)
{
    if (!rt_gc_wb_st.active || !nbytes) return;
    uintptr_t a = (uintptr_t)addr;
    uintptr_t foff = a - rt_gc_wb_st.flat_base;
    if (foff < rt_gc_wb_st.flat_span) {
        size_t pg = (size_t)(foff >> 14);
        size_t wi = pg >> 6;
        uint64_t pb = (uint64_t)1 << (pg & 63u);
        if (rt_gc_wb_st.old_p0_fbits[wi] & pb) {
            rt_gc_wb_range_slow(addr, nbytes);
            return;
        }
        if (RT_ATOMIC_LOAD_RELAXED(&rt_gc_wb_st.all_fbits[wi]) & pb) return;
    }
    if (a - rt_gc_wb_st.old_lmin < rt_gc_wb_st.old_lspan) {
        if (!rt_gc_wb_st.old_lbits || ((a >> 14) != ((a + nbytes - 1u) >> 14)) ||
            ((rt_gc_wb_st.old_lbits[((a >> 14) & 4095u) >> 6] >> ((a >> 14) & 63u)) & 1u)) {
            rt_gc_wb_range_slow(addr, nbytes);
        }
    }
}
typedef struct rt_gc_root_ent {
    const void *addr;
    size_t size;
} rt_gc_root_ent;
typedef struct rt_gc_mod_roots {
    const rt_gc_root_ent *ents;
    size_t nents;
    uint8_t dirty;
    uint8_t registered;
} rt_gc_mod_roots;
void rt_gc_register_mod_roots(rt_gc_mod_roots *m);
void rt_gc_mod_dirty_slow(rt_gc_mod_roots *m);
static inline void rt_gc_mod_dirty(rt_gc_mod_roots *m)
{
    if (!m->dirty) rt_gc_mod_dirty_slow(m);
}
static inline void rt_gc_mod_dirty_val(rt_gc_mod_roots *m, rt_val v)
{
    if (!m->dirty && rt_val_is_ptr(v)) rt_gc_mod_dirty_slow(m);
}
void rt_gc_register_class(rt_class *c);
void rt_gc_class_dirty_slow(rt_class *c);
static inline void rt_gc_class_wb(rt_class *c)
{
    if (c->ready & RT_CLS_GC_STATIC) {
        if (!(c->ready & RT_CLS_GC_DIRTY)) rt_gc_class_dirty_slow(c);
    } else {
        rt_gc_wb(c);
    }
}
void rt_run_main(void (*fn)(int, char **), int argc, char **argv);      /* run main body in a child stack frame below stack_base */
void rt_gc_add_root(const void *addr, size_t size);                     /* register static/global memory range as GC root (always scanned) */
void rt_gc_collect(void);                                               /* run a full conservative mark-sweep cycle */
_Noreturn void rt_fail_fmt(const char *error_name, const char *fmt, ...);   /* printf style, message limited to 1023 bytes */
_Noreturn void rt_fail_str(const char *error_name, rt_str message);         /* any length */
extern void (*rt_fail_hook)(const char *error_name, const char *message);   /* test hook, NULL in generated programs: called first by rt_fail, must not return */

/* ---------- boxing: non-inline constructors ---------- */
rt_val rt_val_str(rt_str s);                                             /* BOXES a str (the conversion str(x) is rt_val_to_str) */
rt_val rt_val_range(rt_int start, rt_int stop, rt_int step);             /* range(...) value; step 0 is ValueError */

/* ---------- big ints (docs/DESIGN.md, "Big ints"; runtime/rt_big.inc) ----------
 * In dynamic rt_val slots (8-byte NaN-boxed), signed 48-bit ints [-2**47, 2**47 - 1] live inline as RT_T_INT and ints outside 48 bits live in a
 * heap rt_big (tag RT_T_BIG, sign and magnitude in 32-bit limbs, least significant first).
 * In statically-typed `int` slots, rt_pint is a register-passed { int64_t i; rt_big *big; } pair: when big == NULL it holds a full 64-bit signed
 * int64_t in [INT64_MIN, INT64_MAX] with zero 48-bit pack/unpack overhead and zero allocation; big != NULL ONLY for values strictly outside int64.
 * The rt_big_* functions take rt_val (RT_T_INT, RT_T_BOOL, RT_T_BIG) and return canonical rt_val (inline RT_T_INT if 48-bit, else RT_T_BIG). */
struct rt_big { int64_t n; int neg; uint32_t d[]; };                      /* n >= 1 limbs, d[n - 1] != 0, neg: the sign */
typedef struct { rt_int i; rt_big *big; } rt_pint;
rt_val rt_big_add(rt_val, rt_val);  rt_val rt_big_mul(rt_val, rt_val);
rt_val rt_big_neg(rt_val);  rt_val rt_big_invert(rt_val);
  void rt_big_divmod(rt_val a, rt_val b, rt_val *q, rt_val *r);
rt_val rt_big_pow(rt_val base, rt_val exp);                              /* exp >= 0 */
rt_val rt_big_shl(rt_val, rt_val);                                       /* ValueError: negative shift count */
int64_t rt_big_bit_length(rt_val);
int64_t rt_big_bit_count(rt_val);                                        /* popcount of the magnitude: int.bit_count() */
int rt_big_cmp(rt_val, rt_val);                                          /* -1, 0, 1 */
double rt_big_to_double(rt_val);                                         /* OverflowError: int too large to convert to float */
double rt_big_frexp(rt_val, int64_t *e);                                 /* a == m * 2**e, 0.5 <= |m| < 1 */
rt_val rt_big_from_double(double);                                       /* the integer part of a finite double */
rt_val rt_big_from_u64(uint64_t magnitude, int neg);
rt_val rt_big_from_wide(rt_wide);
rt_str rt_big_to_str(rt_val);                                            /* decimal; ValueError beyond 4300 digits, like CPython */
rt_str rt_big_to_pow2(rt_val, int bits, bool upper);                     /* digits of |a| in base 2**bits (1, 3, 4), no sign, no prefix */
rt_val rt_big_from_digits(const unsigned char *digs, int64_t n, int base, int neg);   /* digit VALUES, most significant first */
int64_t rt_big_hash(rt_val);                                             /* CPython's hash of an int */
_Noreturn void rt_big_index_fail(int ctx);                               /* 0 IndexError, 1 OverflowError (counts), 2 OverflowError (C ssize_t) */
rt_val rt_big_gcd(rt_val, rt_val);  rt_val rt_big_isqrt(rt_val);  rt_val rt_big_factorial(rt_int n);

static inline rt_pint rt_pi(rt_int i) { rt_pint p; p.i = i; p.big = NULL; return p; }
static inline rt_pint rt_pint_from_big(rt_big *b) { rt_pint p; p.i = 0; p.big = b; return p; }
static inline rt_val rt_pint_to_val(rt_pint p) { return p.big ? rt_val_big(p.big) : rt_val_int(p.i); }
static inline rt_pint rt_val_to_pint(rt_val v)
{
    if (!rt_val_is_big(v)) return rt_pi(rt_val_i48(v));
    rt_int i;
    if (rt_big_to_i64(v, &i)) return rt_pi(i);
    return rt_pint_from_big(rt_val_big_ptr(v));
}
static inline rt_bool rt_pint_all_i64_3(rt_pint a, rt_pint b, rt_pint c) { return (((uintptr_t)a.big | (uintptr_t)b.big | (uintptr_t)c.big) == 0); }
static inline rt_int rt_i64_abs(rt_int a) { return a < 0 ? -a : a; }
static inline rt_int rt_i64_fdiv(rt_int a, rt_int b) { rt_int q = a / b, r = a % b; if (r != 0 && ((r < 0) != (b < 0))) q--; return q; }
static inline rt_int rt_i64_mod(rt_int a, rt_int b) { rt_int r = a % b; if (r != 0 && ((r < 0) != (b < 0))) r += b; return r; }
static inline rt_int rt_i64_shr(rt_int a, rt_int n) { return a < 0 ? rt_wrap(~(~(uint64_t)a >> n)) : (rt_int)((uint64_t)a >> n); }
rt_pint rt_iadd_s(rt_pint, rt_pint);  rt_pint rt_isub_s(rt_pint, rt_pint);  rt_pint rt_imul_s(rt_pint, rt_pint);
rt_pint rt_ineg_s(rt_pint);  rt_pint rt_iabs_s(rt_pint);  rt_pint rt_iinvert_s(rt_pint);
rt_pint rt_ifloordiv_s(rt_pint, rt_pint);  rt_pint rt_imod_s(rt_pint, rt_pint);
rt_pint rt_ishl_s(rt_pint, rt_pint);  rt_pint rt_ishr_s(rt_pint, rt_pint);
rt_pint rt_ibitop_s(int op, rt_pint, rt_pint);
int rt_icmp_s(rt_pint, rt_pint);
static inline rt_pint rt_iadd(rt_pint a, rt_pint b)
{
    if (((uintptr_t)a.big | (uintptr_t)b.big) == 0) {
        uint64_t ua = (uint64_t)a.i, ub = (uint64_t)b.i, ur = ua + ub;
        if ((((ur ^ ua) & (ur ^ ub)) >> 63) == 0) return rt_pi(rt_wrap(ur));
    }
    return rt_iadd_s(a, b);
}
static inline rt_pint rt_isub(rt_pint a, rt_pint b)
{
    if (((uintptr_t)a.big | (uintptr_t)b.big) == 0) {
        uint64_t ua = (uint64_t)a.i, ub = (uint64_t)b.i, ur = ua - ub;
        if ((((ua ^ ub) & (ua ^ ur)) >> 63) == 0) return rt_pi(rt_wrap(ur));
    }
    return rt_isub_s(a, b);
}
static inline rt_pint rt_imul(rt_pint a, rt_pint b)
{
    if (((uintptr_t)a.big | (uintptr_t)b.big) == 0) {
        rt_int ia = a.i, ib = b.i;
        if (((((uint64_t)ia + UINT64_C(0x80000000)) | ((uint64_t)ib + UINT64_C(0x80000000))) >> 32) == 0)
            return rt_pi(ia * ib);
        double p = (double)ia * (double)ib;
        if (p > -9.2e18 && p < 9.2e18) return rt_pi(rt_wrap((uint64_t)ia * (uint64_t)ib));
    }
    return rt_imul_s(a, b);
}
static inline rt_pint rt_ineg(rt_pint a)
{
    if (!a.big && a.i != INT64_MIN) return rt_pi(-a.i);
    return rt_ineg_s(a);
}
static inline rt_pint rt_iabs(rt_pint a)
{
    if (!a.big && a.i != INT64_MIN) return rt_pi(a.i < 0 ? -a.i : a.i);
    return rt_iabs_s(a);
}
static inline rt_pint rt_ifloordiv(rt_pint a, rt_pint b)
{
    if (((uintptr_t)a.big | (uintptr_t)b.big) == 0) {
        rt_int ia = a.i, ib = b.i;
        if (ib != 0 && !(ia == INT64_MIN && ib == -1)) {
            rt_int q = ia / ib, r = ia % ib;
            if (r != 0 && ((r < 0) != (ib < 0))) q--;
            return rt_pi(q);
        }
    }
    return rt_ifloordiv_s(a, b);
}
static inline rt_pint rt_imod(rt_pint a, rt_pint b)
{
    if (((uintptr_t)a.big | (uintptr_t)b.big) == 0) {
        rt_int ia = a.i, ib = b.i;
        if (ib != 0 && !(ia == INT64_MIN && ib == -1)) {
            rt_int r = ia % ib;
            if (r != 0 && ((r < 0) != (ib < 0))) r += ib;
            return rt_pi(r);
        }
    }
    return rt_imod_s(a, b);
}
rt_pint rt_ipow(rt_pint base, rt_pint exp);
static inline rt_pint rt_ishl(rt_pint a, rt_pint n)
{
    if (((uintptr_t)a.big | (uintptr_t)n.big) == 0) {
        rt_int s = n.i;
        if ((uint64_t)s < 63u) {
            rt_int x = a.i;
            uint64_t mag = x < 0 ? ~(uint64_t)x : (uint64_t)x;
            if (mag <= ((uint64_t)INT64_MAX >> s)) return rt_pi(rt_wrap((uint64_t)x << s));
        }
    }
    return rt_ishl_s(a, n);
}
static inline rt_pint rt_ishr(rt_pint a, rt_pint n)
{
    if (((uintptr_t)a.big | (uintptr_t)n.big) == 0 && n.i >= 0) {
        rt_int x = a.i, s = n.i;
        if (s >= 64) return rt_pi(x < 0 ? -1 : 0);
        return rt_pi(x < 0 ? rt_wrap(~(~(uint64_t)x >> s)) : (rt_int)((uint64_t)x >> s));
    }
    return rt_ishr_s(a, n);
}
static inline rt_pint rt_iand(rt_pint a, rt_pint b) { if (((uintptr_t)a.big | (uintptr_t)b.big) == 0) return rt_pi(rt_wrap((uint64_t)a.i & (uint64_t)b.i)); return rt_ibitop_s('&', a, b); }
extern volatile int rt_blk;
rt_pint rt_iadd_o(rt_pint, rt_pint);  rt_pint rt_isub_o(rt_pint, rt_pint);  rt_pint rt_imul_o(rt_pint, rt_pint);
rt_pint rt_ifloordiv_o(rt_pint, rt_pint);  rt_pint rt_imod_o(rt_pint, rt_pint);  rt_pint rt_ishl_o(rt_pint, rt_pint);  rt_pint rt_ishr_o(rt_pint, rt_pint);
rt_pint rt_iand_o(rt_pint, rt_pint);  rt_pint rt_ior_o(rt_pint, rt_pint);  rt_pint rt_ixor_o(rt_pint, rt_pint);
rt_bool rt_ieq_o(rt_pint, rt_pint);  rt_bool rt_ine_o(rt_pint, rt_pint);  rt_bool rt_ilt_o(rt_pint, rt_pint);
rt_bool rt_ile_o(rt_pint, rt_pint);  rt_bool rt_igt_o(rt_pint, rt_pint);  rt_bool rt_ige_o(rt_pint, rt_pint);
static inline rt_pint rt_ior(rt_pint a, rt_pint b)  { if (((uintptr_t)a.big | (uintptr_t)b.big) == 0) return rt_pi(rt_wrap((uint64_t)a.i | (uint64_t)b.i)); return rt_ibitop_s('|', a, b); }
static inline rt_pint rt_ixor(rt_pint a, rt_pint b) { if (((uintptr_t)a.big | (uintptr_t)b.big) == 0) return rt_pi(rt_wrap((uint64_t)a.i ^ (uint64_t)b.i)); return rt_ibitop_s('^', a, b); }
static inline rt_pint rt_iinvert(rt_pint a) { if (!a.big) return rt_pi(rt_wrap(~(uint64_t)a.i)); return rt_iinvert_s(a); }
static inline int rt_icmp(rt_pint a, rt_pint b)
{
    if (((uintptr_t)a.big | (uintptr_t)b.big) == 0) return a.i < b.i ? -1 : a.i > b.i ? 1 : 0;
    return rt_icmp_s(a, b);
}
static inline rt_bool rt_ieq(rt_pint a, rt_pint b) { return ((uintptr_t)a.big | (uintptr_t)b.big) == 0 ? a.i == b.i : rt_icmp_s(a, b) == 0; }
static inline rt_bool rt_ine(rt_pint a, rt_pint b) { return ((uintptr_t)a.big | (uintptr_t)b.big) == 0 ? a.i != b.i : rt_icmp_s(a, b) != 0; }
static inline rt_bool rt_ilt(rt_pint a, rt_pint b) { return ((uintptr_t)a.big | (uintptr_t)b.big) == 0 ? a.i < b.i : rt_icmp_s(a, b) < 0; }
static inline rt_bool rt_ile(rt_pint a, rt_pint b) { return ((uintptr_t)a.big | (uintptr_t)b.big) == 0 ? a.i <= b.i : rt_icmp_s(a, b) <= 0; }
static inline rt_bool rt_igt(rt_pint a, rt_pint b) { return ((uintptr_t)a.big | (uintptr_t)b.big) == 0 ? a.i > b.i : rt_icmp_s(a, b) > 0; }
static inline rt_bool rt_ige(rt_pint a, rt_pint b) { return ((uintptr_t)a.big | (uintptr_t)b.big) == 0 ? a.i >= b.i : rt_icmp_s(a, b) >= 0; }
static inline rt_bool rt_itruth(rt_pint a) { return a.big != NULL || a.i != 0; }
static inline rt_int rt_idx(rt_pint a)
{
    if (!a.big) return a.i;
    rt_big_index_fail(0);
}
static inline rt_int rt_icount(rt_pint a)
{
    if (!a.big) return a.i;
    rt_big_index_fail(1);
}
rt_pint rt_rng_big_at(rt_pint start, rt_pint step, uint64_t k);
rt_pint rt_range_len_big(rt_pint start, rt_pint stop, rt_pint step);
uint64_t rt_pint_sat_u64(rt_pint n);
rt_pint rt_range_arg(rt_val v);
static inline uint64_t rt_rng_len(rt_pint start, rt_pint stop, rt_pint step)
{
    return rt_pint_all_i64_3(start, stop, step) ? rt_range_len(start.i, stop.i, step.i) : rt_pint_sat_u64(rt_range_len_big(start, stop, step));
}
rt_float rt_itruediv(rt_pint a, rt_pint b);
static inline rt_float rt_ito_float(rt_pint a) { return !a.big ? (rt_float)a.i : rt_big_to_double(rt_val_big(a.big)); }
rt_int rt_cmp_pf(rt_pint a, rt_float f);
rt_pint rt_ifrom_float(rt_float);
rt_str rt_pint_to_str(rt_pint);  void rt_write_pint(rt_pint);
rt_pint rt_str_to_pint(rt_str);
rt_pint rt_big_lit(rt_str);
rt_pint rt_val_as_pint(rt_val);
static inline int rt_cmp_fp(rt_float f, rt_pint b) { int c = (int)rt_cmp_pf(b, f); return c == 2 ? 2 : -c; }
static inline rt_int rt_isl(rt_pint a)
{
    if (!a.big) return a.i;
    return a.big->neg ? -((rt_int)1 << 62) : ((rt_int)1 << 62);
}


/* ---------- unboxing: check the tag, else `TypeError: expected int, got str` ---------- */
rt_int rt_val_as_int(rt_val);            /* tag int only (a bool is rejected: it would lose its type) */
rt_int rt_val_count(rt_val);             /* a repeat count held by a Value: int or bool, else TypeError: can't multiply sequence by non-int of type 'str' */
rt_float rt_val_as_float(rt_val);        /* tag float only */
rt_bool rt_val_as_bool(rt_val);
rt_str rt_val_as_str(rt_val);
rt_none rt_val_as_none(rt_val);
rt_list *rt_val_as_list(rt_val);
rt_dict *rt_val_as_dict(rt_val);
rt_tuple *rt_val_as_tuple(rt_val);
rt_obj *rt_val_as_obj(rt_val);
rt_class *rt_val_as_class(rt_val);
rt_func *rt_val_as_func(rt_val);
rt_num rt_val_as_num(rt_val);            /* int, float or bool tag (same object), else TypeError: expected number, got str */

/* ---------- strings (UTF-8, indices count code points) ---------- */
rt_int rt_ord(rt_str s);                                                 /* TypeError: ord() expected a character, but string of length N found */
rt_int rt_ord_val(rt_val v);                                             /* ord() of a Value: str, bytes or bytearray of length 1; TypeError texts as CPython */
rt_str rt_chr(rt_int c);                                                 /* ValueError: chr() arg not in range(0x110000); a surrogate is accepted (3 bytes) but writing it fails */
rt_str rt_str_index(rt_str s, rt_int i);                                 /* negative ok; IndexError: string index out of range */
rt_str rt_str_slice(rt_str s, rt_bool has_a, rt_int a, rt_bool has_b, rt_int b, rt_bool has_c, rt_int c);   /* ValueError: slice step cannot be zero */
rt_str rt_str_upper(rt_str s);  rt_str rt_str_lower(rt_str s);          /* CPython full case mapping, final sigma */
rt_str rt_str_repr(rt_str s);                                            /* repr(str) with CPython's quote choice and escapes */
rt_bool rt_str_next(rt_str s, int64_t *byte_pos, rt_str *ch);            /* *byte_pos starts at 0; yields one code point per call */

/* ---------- list ---------- */
rt_list *rt_list_new(void);  rt_list *rt_list_new_cap(int64_t cap);  rt_list *rt_list_new_int_cap(int64_t cap);
void rt_list_box(rt_list *l);                                            /* promote in place to RT_LIST_VAL (all aliases see it) */
extern rt_list *rt_argv;                                                 /* sys.argv, a list of str; only the forms the checker allows read it (never element 0) */
rt_list *rt_list_from(int64_t n, const rt_val *items);                   /* copies */
rt_list *rt_list_from_i64(int64_t n, const rt_int *items);               /* copies plain int64_t items as RT_LIST_INT */
rt_list *rt_list_from_sbox(const rt_str_box *sbox, const uint32_t *idx, int64_t n);
rt_list *rt_list_copy(const rt_list *l);
static inline rt_int rt_list_len(const rt_list *l) { return l->len; }
static inline rt_val rt_list_item(const rt_list *l, int64_t i) { return l->kind == RT_LIST_INT ? rt_val_int(l->u.i[i]) : l->u.v[i]; }
void rt_list_append_slow(rt_list *l, rt_val v);
static inline void rt_list_append(rt_list *l, rt_val v)
{
    if (!rt_mt_is_active() && l->len < l->cap) {
        if (l->kind == RT_LIST_INT) {
            if (rt_val_is_int(v)) { l->u.i[l->len++] = rt_val_i48(v); return; }
        } else if (l->kind == RT_LIST_VAL) {
            rt_val *p = &l->u.v[l->len++];
            *p = v;
            rt_gc_wb_buf_val(l->u.v, (size_t)l->cap * sizeof(rt_val), p, v);
            return;
        }
    }
    rt_list_append_slow(l, v);
}
static inline void rt_list_append_i64(rt_list *l, rt_int x)
{
    if (!rt_mt_is_active() && l->kind == RT_LIST_INT && l->len < l->cap) { l->u.i[l->len++] = x; return; }
    rt_list_append_slow(l, rt_val_int(x));
}
static inline void rt_list_append_pint(rt_list *l, rt_pint p)
{
    if (!rt_mt_is_active() && !p.big && l->kind == RT_LIST_INT && l->len < l->cap) { l->u.i[l->len++] = p.i; return; }
    rt_list_append_slow(l, rt_pint_to_val(p));
}
static inline rt_pint rt_list_sum_i64(rt_pint acc, const rt_int *p, rt_int n)
{
    rt_int k = 0;
    if (!acc.big) {
        uint64_t ua = (uint64_t)acc.i;
        for (; k < n; k++) {
            uint64_t ub = (uint64_t)p[k], ur = ua + ub;
            if ((((ur ^ ua) & (ur ^ ub)) >> 63) != 0) break;
            ua = ur;
        }
        acc.i = rt_wrap(ua);
    }
    for (; k < n; k++) acc = rt_iadd(acc, rt_pi(p[k]));
    return acc;
}
rt_val rt_list_get_slow(rt_list *l, rt_int i);
static inline rt_val rt_list_get(rt_list *l, rt_int i)                   /* IndexError: list index out of range */
{
    if (!rt_mt_is_active() && (uint64_t)i < (uint64_t)l->len)
        return l->kind == RT_LIST_INT ? rt_val_int(l->u.i[i]) : l->u.v[i];
    return rt_list_get_slow(l, i);
}
void rt_list_set_slow(rt_list *l, rt_int i, rt_val v);
static inline void rt_list_set(rt_list *l, rt_int i, rt_val v)           /* IndexError: list assignment index out of range */
{
    if (!rt_mt_is_active() && (uint64_t)i < (uint64_t)l->len) {
        if (l->kind == RT_LIST_INT) {
            if (rt_val_is_int(v)) { l->u.i[i] = rt_val_i48(v); return; }
        } else if (l->kind == RT_LIST_VAL) {
            rt_val *p = &l->u.v[i];
            *p = v;
            rt_gc_wb_buf_val(l->u.v, (size_t)l->cap * sizeof(rt_val), p, v);
            return;
        }
    }
    rt_list_set_slow(l, i, v);
}
static inline void rt_list_set_pint(rt_list *l, rt_int i, rt_pint p)
{
    if (!rt_mt_is_active() && !p.big && l->kind == RT_LIST_INT && (uint64_t)i < (uint64_t)l->len) { l->u.i[i] = p.i; return; }
    rt_list_set(l, i, rt_pint_to_val(p));
}
void rt_list_delete(rt_list *l, rt_int i);                               /* del l[i]: IndexError: list assignment index out of range */
rt_list *rt_list_slice(rt_list *l, rt_bool has_a, rt_int a, rt_bool has_b, rt_int b, rt_bool has_c, rt_int c);
rt_list *rt_list_concat(rt_list *a, rt_list *b);  rt_list *rt_list_repeat(rt_list *l, rt_int n);
void rt_list_extend(rt_list *l, rt_val iterable);
void rt_list_splice(rt_list *l, int64_t start, int64_t stop, rt_list *src);   /* l[start:stop] = src's items (list_ass_slice) */
void rt_list_delslice(rt_list *l, int64_t start, int64_t step, int64_t cnt);   /* deletes the cnt items start, start + step, ... */
rt_bool rt_list_contains(rt_list *l, rt_val x);

/* ---------- tuple ---------- */
rt_tuple *rt_tuple_new(int64_t n);                                       /* n items, all None; fill with t->items[k] = ... */
rt_tuple *rt_tuple_from(int64_t n, const rt_val *items);                 /* copies */
rt_tuple *rt_tuple_from_sbox(const rt_str_box *sbox, const uint32_t *idx, int64_t n);
rt_tuple *rt_tuple_from_list(const rt_list *l);
rt_tuple *rt_tuple_empty(void);
static inline rt_int rt_tuple_len(const rt_tuple *t) { return t->len; }
rt_val rt_tuple_get(rt_tuple *t, rt_int i);                              /* IndexError: tuple index out of range */
rt_tuple *rt_tuple_slice(rt_tuple *t, rt_bool has_a, rt_int a, rt_bool has_b, rt_int b, rt_bool has_c, rt_int c);
rt_tuple *rt_tuple_concat(rt_tuple *a, rt_tuple *b);  rt_tuple *rt_tuple_repeat(rt_tuple *t, rt_int n);
rt_bool rt_tuple_contains(rt_tuple *t, rt_val x);

/* ---------- dict (insertion ordered; 1 == 1.0 == True are one key; unhashable key: TypeError: unhashable type: 'list') ---------- */
rt_dict *rt_dict_new(void);  rt_dict *rt_dict_new_cap(int64_t n);
rt_dict *rt_dict_from_sbox_pairs(const rt_str_box *sbox, const uint32_t *idx, int64_t npairs);
static inline rt_int rt_dict_len(const rt_dict *d) { return d->len; }
rt_bool rt_dict_lookup(rt_dict *d, rt_val key, rt_val *out);             /* false when absent (no error), *out untouched */
rt_val rt_dict_get(rt_dict *d, rt_val key);                              /* KeyError: <repr of key> */
rt_bool rt_dict_has(rt_dict *d, rt_val key);
void rt_dict_set(rt_dict *d, rt_val key, rt_val v);                      /* existing key keeps its position */
void rt_dict_delete(rt_dict *d, rt_val key);                             /* KeyError: <repr of key> */
rt_val rt_dict_keys(rt_dict *d);  rt_val rt_dict_values(rt_dict *d);  rt_val rt_dict_items(rt_dict *d);   /* views (tag RT_T_VIEW) */

/* ---------- iteration: rt_iter it = rt_val_iter(x); rt_val v; while (rt_iter_next(&it, &v)) { ... } ---------- */
rt_iter rt_val_iter(rt_val x);                                           /* TypeError: 'int' object is not iterable */
rt_bool rt_iter_next(rt_iter *it, rt_val *out);                          /* list: live; dict: RuntimeError: dictionary changed size during iteration */
rt_iter rt_tuple_iter(rt_tuple *t);  rt_iter rt_dict_iter(rt_dict *d);   /* dict: keys */
rt_iter rt_str_iter(rt_str s);                                           /* yields one-character strs */
rt_iter rt_range_iter(rt_int start, rt_int stop, rt_int step);
rt_bool rt_iter_next_ext(rt_iter *it, rt_val *out);                      /* the enumerate / zip / reversed kinds (rt_iterfn.inc); rt_iter_next calls it */
rt_bool rt_iter_next_n(rt_iter *it, rt_val *fill);                       /* enumerate / zip only: the next item's parts written into fill[] (no tuple), for `for i, x in enumerate(xs)` */
rt_iter rt_iter_enumerate(rt_iter inner, rt_pint start);                 /* enumerate(inner, start): yields (index, item) tuples; start and the index are ints of any size */
rt_iter rt_iter_zip(int64_t n, const rt_iter *subs, rt_bool strict);     /* zip(...): stops at the shortest (strict: ValueError when the lengths differ); zip() yields nothing */
rt_val rt_key_builtin(const char *name);                                 /* the builtin len / abs / str / repr / bool as a function value, for key= */
rt_iter rt_iter_reversed(rt_val x);                                      /* reversed(x): list (live), tuple, str, range, dict, dict view; else TypeError: 'set' object is not reversible */
rt_iter rt_iter_reversed_range(rt_int start, rt_int stop, rt_int step);  /* reversed(range(...)) without building the range */
rt_val rt_val_range_big(rt_pint start, rt_pint stop, rt_pint step);      /* the range value of range(start, stop, step) with ints of any size and any number of items (more than 2**63 - 1 are only an error of len()) */
rt_val rt_val_range_lazy(rt_pint start, rt_pint stop, rt_pint step);     /* the same: the bounds are kept in big[] and the length is computed when needed */
rt_iter rt_range_iter_big(rt_pint start, rt_pint stop, rt_pint step);
rt_iter rt_iter_reversed_range_big(rt_pint start, rt_pint stop, rt_pint step);
static inline rt_val rt_val_rangep(rt_pint start, rt_pint stop, rt_pint step)
{
    return rt_pint_all_i64_3(start, stop, step) ? rt_val_range(start.i, stop.i, step.i) : rt_val_range_big(start, stop, step);
}
static inline rt_iter rt_range_iterp(rt_pint start, rt_pint stop, rt_pint step)
{
    return rt_pint_all_i64_3(start, stop, step) ? rt_range_iter(start.i, stop.i, step.i) : rt_range_iter_big(start, stop, step);
}
static inline rt_iter rt_iter_reversed_rangep(rt_pint start, rt_pint stop, rt_pint step)
{
    return rt_pint_all_i64_3(start, stop, step) ? rt_iter_reversed_range(start.i, stop.i, step.i) : rt_iter_reversed_range_big(start, stop, step);
}
rt_val rt_iter_collect(rt_iter it);                                      /* the remaining items as a new list value */
rt_val rt_sorted(rt_val iterable, rt_val key, rt_bool reverse);          /* sorted(iterable, key=, reverse=): a new list; key None: no key function */
rt_val rt_minmax_key(rt_val iterable, rt_val key, rt_bool is_max, rt_bool has_default, rt_val dflt);   /* min / max (iterable, key=, default=) */
rt_val rt_minmax_args_key(int64_t n, const rt_val *args, rt_val key, rt_bool is_max);                    /* min / max (a, b, ..., key=) */

/* ---------- generic (Value) operations; numeric tags delegate to rt_num_* ---------- */
rt_val rt_val_add(rt_val a, rt_val b);  rt_val rt_val_sub(rt_val a, rt_val b);  rt_val rt_val_mul(rt_val a, rt_val b);
rt_val rt_val_append(rt_val a, rt_val b);                                /* rt_val_add for `x += y` and `x = x + y`: strings append in place when they can */
void rt_aug_set(rt_val a, rt_val b);  void rt_aug_clear(void);          /* around the operator of `a op= b` on Values: an unsupported pair says "op=" (rt_val.inc) */
rt_val rt_val_truediv(rt_val a, rt_val b);
rt_val rt_val_matmul(rt_val a, rt_val b);  rt_val rt_val_imatmul(rt_val a, rt_val b);   /* a @ b, a @= b: instances only (__matmul__, __rmatmul__, __imatmul__) */  rt_val rt_val_floordiv(rt_val a, rt_val b);  rt_val rt_val_mod(rt_val a, rt_val b);
rt_val rt_val_pow(rt_val a, rt_val b);  rt_val rt_val_shl(rt_val a, rt_val b);  rt_val rt_val_shr(rt_val a, rt_val b);
rt_val rt_val_and(rt_val a, rt_val b);  rt_val rt_val_or(rt_val a, rt_val b);  rt_val rt_val_xor(rt_val a, rt_val b);
rt_val rt_val_neg(rt_val a);  rt_val rt_val_pos(rt_val a);  rt_val rt_val_invert(rt_val a);  rt_val rt_val_abs(rt_val a);

rt_bool rt_val_eq(rt_val a, rt_val b);  rt_bool rt_val_ne(rt_val a, rt_val b);
rt_bool rt_val_lt(rt_val a, rt_val b);  rt_bool rt_val_le(rt_val a, rt_val b);
rt_bool rt_val_gt(rt_val a, rt_val b);  rt_bool rt_val_ge(rt_val a, rt_val b);      /* TypeError: '<' not supported between instances of 'int' and 'str' */
rt_val rt_val_richcmp(int op, rt_val a, rt_val b);                                  /* op: 0=EQ, 1=NE, 2=LT, 3=LE, 4=GT, 5=GE; returns rich comparison result (may be non-bool) */
rt_bool rt_val_truthy(rt_val a);
static inline rt_val rt_vadd(rt_val a, rt_val b) { return rt_val_both_int(a, b) ? rt_val_int(rt_val_i48(a) + rt_val_i48(b)) : rt_val_add(a, b); }
static inline rt_val rt_vappend(rt_val a, rt_val b) { return rt_val_both_int(a, b) ? rt_val_int(rt_val_i48(a) + rt_val_i48(b)) : rt_val_append(a, b); }
static inline rt_val rt_vsub(rt_val a, rt_val b) { return rt_val_both_int(a, b) ? rt_val_int(rt_val_i48(a) - rt_val_i48(b)) : rt_val_sub(a, b); }
static inline rt_val rt_vmul(rt_val a, rt_val b)
{
    if (rt_val_both_int(a, b)) {
        rt_int ia = rt_val_i48(a), ib = rt_val_i48(b);
        if (((((uint64_t)ia + UINT64_C(0x80000000)) | ((uint64_t)ib + UINT64_C(0x80000000))) >> 32) == 0)
            return rt_val_int(ia * ib);
    }
    return rt_val_mul(a, b);
}
static inline rt_val rt_vfloordiv(rt_val a, rt_val b)
{
    if (rt_val_both_int(a, b)) {
        rt_int ia = rt_val_i48(a), ib = rt_val_i48(b);
        if (ib != 0) {
            rt_int q = ia / ib, r = ia % ib;
            if (r != 0 && ((r < 0) != (ib < 0))) q--;
            return rt_val_int(q);
        }
    }
    return rt_val_floordiv(a, b);
}
static inline rt_val rt_vmod(rt_val a, rt_val b)
{
    if (rt_val_both_int(a, b)) {
        rt_int ia = rt_val_i48(a), ib = rt_val_i48(b);
        if (ib != 0) {
            rt_int r = ia % ib;
            if (r != 0 && ((r < 0) != (ib < 0))) r += ib;
            return rt_val_int_inline(r);
        }
    }
    return rt_val_mod(a, b);
}
static inline rt_val rt_vand(rt_val a, rt_val b) { if (rt_val_both_int(a, b)) { rt_val r; r.bits = a.bits & b.bits; return r; } return rt_val_and(a, b); }
static inline rt_val rt_vor(rt_val a, rt_val b)  { if (rt_val_both_int(a, b)) { rt_val r; r.bits = a.bits | b.bits; return r; } return rt_val_or(a, b); }
static inline rt_val rt_vxor(rt_val a, rt_val b) { if (rt_val_both_int(a, b)) { rt_val r; r.bits = a.bits ^ b.bits; return r; } return rt_val_xor(a, b); }
static inline rt_bool rt_veq(rt_val a, rt_val b) { return rt_val_both_int(a, b) ? a.bits == b.bits : rt_val_eq(a, b); }
static inline rt_bool rt_vne(rt_val a, rt_val b) { return rt_val_both_int(a, b) ? a.bits != b.bits : rt_val_ne(a, b); }
static inline rt_bool rt_vlt(rt_val a, rt_val b) { return rt_val_both_int(a, b) ? rt_val_i48(a) < rt_val_i48(b) : rt_val_lt(a, b); }
static inline rt_bool rt_vle(rt_val a, rt_val b) { return rt_val_both_int(a, b) ? rt_val_i48(a) <= rt_val_i48(b) : rt_val_le(a, b); }
static inline rt_bool rt_vgt(rt_val a, rt_val b) { return rt_val_both_int(a, b) ? rt_val_i48(a) > rt_val_i48(b) : rt_val_gt(a, b); }
static inline rt_bool rt_vge(rt_val a, rt_val b) { return rt_val_both_int(a, b) ? rt_val_i48(a) >= rt_val_i48(b) : rt_val_ge(a, b); }
static inline rt_bool rt_vtruthy(rt_val a) { return rt_val_is_int(a) ? a.bits != 0u : rt_val_is_bool(a) ? rt_val_bval(a) : rt_val_is_none(a) ? false : rt_val_truthy(a); }
int64_t rt_val_hash(rt_val a);                                           /* TypeError: unhashable type: 'list' */
rt_int rt_val_len(rt_val a);                                             /* TypeError: object of type 'int' has no len() */
rt_val rt_val_getitem(rt_val x, rt_val i);                               /* x[i] */
void rt_val_setitem(rt_val x, rt_val i, rt_val v);                       /* x[i] = v */
void rt_val_delitem(rt_val x, rt_val i);                                 /* del x[i] */
rt_val rt_val_slice(rt_val x, rt_val a, rt_val b, rt_val c);             /* x[a:b:c]; a None bound (RT_T_NONE) is absent */
void rt_val_setslice(rt_val x, rt_val a, rt_val b, rt_val c, rt_val v);  /* x[a:b:c] = v: a list only; any iterable v; a None bound is absent */
void rt_val_delslice(rt_val x, rt_val a, rt_val b, rt_val c);            /* del x[a:b:c]: a list only */
rt_bool rt_val_contains(rt_val container, rt_val item);                  /* item in container */
rt_str rt_val_to_str(rt_val a);                                          /* str(a) */
rt_str rt_val_repr(rt_val a);                                            /* repr(a), CPython format, recursive structures print [...] */
rt_str rt_val_ascii(rt_val a);                                           /* ascii(a): repr(a) with every character above U+007F escaped (\xhh \uhhhh \Uhhhhhhhh) */
rt_str rt_str_ascii(rt_str s);                                           /* ascii(s) of a str */
rt_str rt_val_format(rt_val v, rt_str spec);                             /* format(v, spec) for every tag (f-strings): CPython's format-spec mini-language, ValueError / TypeError texts */
rt_str rt_fmt_int(rt_pint v, rt_str spec);  rt_str rt_fmt_float(rt_float x, rt_str spec);  rt_str rt_fmt_str(rt_str s, rt_str spec);   /* the same for a typed int / float / str */
rt_val rt_bytes_format(rt_val fmt, rt_val args);                         /* fmt % args for a bytes or bytearray fmt (CPython's _PyBytes_FormatEx); the result has fmt's type */
rt_str rt_str_format(rt_str fmt, rt_val args);                           /* fmt % args, printf-style, exactly CPython's `str % args` (a tuple is the argument list, a dict/list/range
                                                                          * serves %(key)s); every failure is CPython's TypeError / ValueError / KeyError / OverflowError text */
rt_str rt_str_fmt_method(rt_str tmpl, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw);   /* tmpl.format(*args, **{kn[i]: kv[i]}), CPython's text for every error */
void rt_write_val(rt_val a);                                             /* print(a) of one value (no newline); a str is written raw */
rt_str rt_val_type_name(rt_val a);                                       /* int float bool str NoneType list dict tuple function type range dict_keys ... class name */
rt_bool rt_val_isinstance_kind(rt_val v, int kind);                      /* kind is an RT_T_* tag; RT_T_INT also accepts a bool */
rt_val rt_val_sum(rt_val iterable);                                      /* sum(iterable), start 0, CPython's float summation */
rt_val rt_val_sum_start(rt_val iterable, rt_val start);                  /* sum(iterable, start): rejects str/bytes/bytearray start as in CPython */
rt_val rt_val_min(rt_val iterable);  rt_val rt_val_max(rt_val iterable); /* min(iterable) / max(iterable); ValueError when empty */

/* sum / min / max one item at a time. A generator expression that is the sole argument of sum, min or max is not built as a list: the
 * compiler fuses its loops into the consumer, each item is produced and then handed to a step function before the next is produced
 * (docs/DESIGN.md "Generator expressions"). rt_val_sum and rt_minmax_key run on the same accumulators. */

typedef struct {
    rt_wide isum;       /* phase 0: the int sum; CPython's int phase never overflows, only the final result must fit in 64 bits */
    double hi, lo;      /* phase 1: Neumaier compensated float sum */
    rt_val res;         /* phase 2: the running result of ordinary adds */
    int phase;
} rt_sum_acc;
void rt_sum_init(rt_sum_acc *a);
void rt_sum_slow(rt_sum_acc *a, rt_val x);
rt_val rt_sum_done(rt_sum_acc *a);                                       /* OverflowError when an all-int sum does not fit in 64 bits */
static inline void rt_sum_step(rt_sum_acc *a, rt_val x)
{
    if (a->phase == 0 && (rt_val_is_int(x) || rt_val_is_bool(x))) rt_wide_add_i64(&a->isum, rt_val_i48(x));
    else rt_sum_slow(a, x);
}
static inline void rt_sum_step_int(rt_sum_acc *a, rt_pint v)
{
    if (a->phase == 0 && !v.big) rt_wide_add_i64(&a->isum, v.i);
    else rt_sum_slow(a, rt_pint_to_val(v));
}
typedef struct {
    rt_val best, best_key, key;
    rt_bool have, is_max, keyed;
} rt_minmax_acc;
void rt_minmax_init(rt_minmax_acc *a, rt_val key, rt_bool is_max);       /* key None: compare the items themselves */
void rt_minmax_step(rt_minmax_acc *a, rt_val x);                         /* the first of equal items wins (a strict < / > replaces) */
rt_val rt_minmax_done(rt_minmax_acc *a, rt_bool has_default, rt_val dflt);   /* ValueError when empty and there is no default */
rt_val rt_val_min2(rt_val a, rt_val b);  rt_val rt_val_max2(rt_val a, rt_val b);   /* min(a, b) / max(a, b): first wins ties */
rt_val rt_val_to_list(rt_val iterable);  rt_val rt_val_to_tuple(rt_val iterable);   /* list(x), tuple(x): results are list / tuple values */
rt_val rt_val_to_int(rt_val a);  rt_val rt_val_to_float(rt_val a);       /* int(x), float(x) for int/float/bool/ASCII str */
rt_val rt_val_complex(double re, double im);                             /* complex(re, im) */
rt_val rt_val_pow_cx(rt_val a, rt_val b);                                /* a ** b with real-to-complex promotion (links rt_complex) */
rt_val rt_f3_pow_cx(rt_val *a, int64_t n);                               /* pow(a, b[, c]) with real-to-complex promotion */
rt_float rt_complex_real(rt_val v);  rt_float rt_complex_imag(rt_val v); /* z.real, z.imag */
rt_float rt_complex_abs(rt_val v);                                       /* abs(z) */
rt_val rt_complex_construct(rt_val *a, int64_t n);                       /* complex(*args) */
rt_val rt_complex_construct_kw(rt_val *a, int64_t n, const char *const *kn, rt_val *kv, int64_t nkw);   /* complex(*args, **kwargs) */
rt_val rt_val_call(rt_val f, rt_val *args, int64_t nargs);               /* call a function value: TypeError: f() takes N positional arguments but M were given */
/* the F3 builtins (runtime/rt_f3.inc): the arguments boxed in an array, CPython's results and error texts */
rt_val rt_f3_callable(rt_val *a, int64_t n);  rt_val rt_f3_hash(rt_val *a, int64_t n);  rt_val rt_f3_id(rt_val *a, int64_t n);
rt_val rt_f3_divmod(rt_val *a, int64_t n);  rt_val rt_f3_pow(rt_val *a, int64_t n);  rt_val rt_f3_round(rt_val *a, int64_t n);
rt_val rt_f3_bin(rt_val *a, int64_t n);  rt_val rt_f3_oct(rt_val *a, int64_t n);  rt_val rt_f3_hex(rt_val *a, int64_t n);  rt_val rt_f3_ascii(rt_val *a, int64_t n);
rt_val rt_f3_dir(rt_val *a, int64_t n);                                  /* dir(m) of a native module: the sorted attribute names */
rt_val rt_f3_input(rt_val *a, int64_t n);                                /* input([prompt]) */
rt_val rt_f3_dir_dict(rt_val d);                                         /* dir() in a class body: sorted string keys of the namespace mapping */
extern rt_class rt_type_map;                                             /* the class `map` (runtime/rt_core_itertools.inc) */
extern rt_class rt_type_filter;                                          /* the class `filter` (runtime/rt_core_itertools.inc) */
rt_bool rt_f3_isinstance(rt_val x, rt_val spec);                         /* isinstance(x, spec) with spec computed at run time: a class or a nested tuple of classes */
rt_list *rt_unpack(rt_val x, int64_t n, int64_t star);                   /* tuple unpacking: n values of the iterable x as a list; star = index of the starred target or -1; the starred slot holds a list; CPython's ValueError / TypeError texts */
/* rt_unpack_mode is a per-thread macro on rt_tls_get()->unpack_mode */
rt_val rt_val_call_method(rt_val recv, const char *name, rt_val *args, int64_t nargs);   /* list.append dict.keys/values/items str.upper/lower; instance receivers: see rt_obj_call_method below */
rt_val rt_val_call_method_nm(rt_val recv, const rt_name *nm, rt_val *args, int64_t nargs);
rt_val rt_str_call_method(rt_str s, const char *name, rt_val *args, int64_t nargs);       /* s.name(args) for a receiver of static type str (typed method calls, milestone 3) */
rt_val rt_str_call_method_nm(rt_str s, const rt_name *nm, rt_val *args, int64_t nargs);
void rt_list_sort_kw(rt_list *l, rt_val key, rt_val reverse);                              /* l.sort(key=key, reverse=reverse); key None: no key function */
void rt_dict_update_kw(rt_val d, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw);   /* d.update(m, **kw) on a dict: the positional mapping or pairs first, then the keywords */
rt_val rt_val_sort_kw(rt_val recv, rt_val key, rt_val reverse);                            /* the same on a receiver of unknown type */

/* ---------- sets (runtime/rt_set.inc) ---------- */
rt_val rt_set_empty(int frozen);                                         /* set() / frozenset() */
rt_val rt_set_from(rt_val iterable, int frozen);                         /* set(x) / frozenset(x): one by one, a set is merged, a dict is presized (CPython's set_update_internal) */
rt_val rt_set_display(int64_t n, const rt_val *items);                   /* {a, b, ...}: BUILD_SET, the items are added in order */
rt_val rt_set_display_const(int64_t n, const rt_val *items);             /* {1, 2, 3, ...} of three or more constants: CPython builds a frozenset constant and merges it into a new set */
void rt_set_add(rt_set *s, rt_val key);                                  /* TypeError: cannot use 'list' as a set element (unhashable type: 'list') */
void rt_set_update(rt_set *s, rt_val iterable);                          /* {*x} / set.update helper: merges set, iterates dict/iterable */
rt_bool rt_set_has(rt_set *s, rt_val key);                               /* key in s (a set key is looked up as a frozenset) */
rt_val rt_set_call_method(rt_val recv, const char *name, rt_val *args, int64_t nargs);   /* s.add(x) ... on a set or frozenset */
rt_bool rt_set_iter_next(rt_iter *it, rt_val *out);
rt_iter rt_set_iter(rt_set *s);
rt_val rt_val_dict_ior(rt_val a, rt_val b);  /* dict |= x in place (dict.update) */
rt_val rt_val_ior(rt_val a, rt_val b);  rt_val rt_val_iand(rt_val a, rt_val b);  /* a |= b, a &= b, a -= b, a ^= b: in place for a set, else the plain operator */
rt_val rt_val_isub(rt_val a, rt_val b);  rt_val rt_val_ixor(rt_val a, rt_val b);

/* ======================= classes, instances, attributes, function values, globals (milestone 2, round 2) =======================
 * Error texts are CPython's (checked against python3 3.15; 3.12 words the same except where a comment says so). */

/* ---------- interned names ---------- */
const rt_name *rt_name_intern(rt_str s);                                 /* the same bytes always give the same pointer */
void rt_nm_init(const rt_name **dst, const rt_str_chunk *chunks, size_t nchunks, const uint16_t *lens);
const rt_name *rt_name_c(const char *s);                                 /* interns a C string */
const rt_name *rt_name_of_val(rt_val v);                                 /* a computed name: v must be a str, else TypeError: attribute name must be string, not 'int' */
void rt_mro_cache_invalidate(void);                                      /* bump global MRO lookup cache epoch after any class mutation */
extern uint64_t rt_mro_epoch;                                            /* global MRO/GC epoch for per-callsite inline caches */

/* ---------- classes and instances ---------- */
rt_obj *rt_obj_new(rt_class *c, size_t size);                            /* zeroed, arena allocated, hdr.cls = c, size at least sizeof(rt_obj) */
void rt_class_define(rt_class *c, const char *const *method_names, rt_val *funcs, int64_t n);   /* sets slots[name].fn = funcs[k], set = 1 for each of the n methods (the class statement) */
rt_slot *rt_class_slot(rt_class *c, const rt_name *name);               /* the slot of a method name, NULL when the class has none (also resolves the name ids) */
rt_bool rt_val_isinstance_class(rt_val v, rt_class *c);                 /* v is an instance of exactly c (no inheritance) */
rt_bool rt_class_is_subclass(rt_class *c, rt_class *base);              /* base is in c's mro (a class is a subclass of itself) */
_Noreturn void rt_attr_fail_obj(const rt_class *c, const char *name);   /* AttributeError: 'Point' object has no attribute 'z' */
_Noreturn void rt_attr_fail_class(const rt_class *c, const char *name); /* AttributeError: type object 'Config' has no attribute 'debug' */
rt_bool rt_obj_extra_get(const rt_obj *o, const rt_name *name, rt_val *out);   /* the per-instance table only (false when absent) */

/* ---------- attributes by name (any receiver: instance, class, function, bound method, builtin value) ---------- */
rt_val rt_val_getattr(rt_val o, const rt_name *name);                    /* getattr(o, name): AttributeError when absent; methods come back bound */
rt_val rt_val_getattr_default(rt_val o, const rt_name *name, rt_val dflt);   /* getattr(o, name, dflt): AttributeError only is caught */
void rt_val_setattr(rt_val o, const rt_name *name, rt_val v);            /* a field name writes the field (present = 1), another name goes to the instance table */
rt_bool rt_val_hasattr(rt_val o, const rt_name *name);
void rt_val_delattr(rt_val o, const rt_name *name);                      /* a field needs a present flag (else NotImplementedError); AttributeError when absent */

/* ---------- per-callsite inline caches (plain ISO C11, GC-safe via rt_mro_epoch) ---------- */
enum {
    RT_AIC_EMPTY = 0,
    RT_AIC_FIELD = 1,          /* fixed struct field (offset, present_offset); guarded by (cls, shape, epoch) */
    RT_AIC_SHAPE_SLOT = 2,     /* dynamic attr in shape bag: bag->slots[offset]; guarded by (cls, shape, epoch) */
    RT_AIC_CLASS_VAL = 3,      /* non-descriptor class attr (val cached); guarded by (cls, shape, epoch) */
    RT_AIC_PROPERTY = 4,       /* exact builtin property with direct 1-param plain C fget & no __getattr__ */
    RT_AIC_BOUND = 5,          /* class method rt_func*; guarded by (cls, shape, epoch), else bind */
    RT_AIC_CLS_VAL = 6,        /* attribute on RT_T_CLASS receiver (non-descriptor or staticmethod) */
    RT_AIC_PROPERTY_ENV = 7,   /* exact builtin property with direct 1-param closure fget (has_env & 1) & no __getattr__ */
    RT_AIC_PROPERTY_CALL = 8,  /* exact builtin property with general rt_func fget & no __getattr__ */
    RT_AIC_DICT_MODE = 9       /* dict-mode instance/module: direct dict_lookup_name on bag->slots[0] */
};
typedef struct {
    const rt_class *cls;
    uint64_t ep_shape;         /* ((uint64_t)epoch32 << 32) | shape_id */
    rt_val val;
    int16_t offset;
    int16_t present_offset;
    uint8_t kind;
    uint8_t next;              /* 2-bit round-robin cursor stored in e[0].next */
    uint16_t _pad;
} rt_attr_ic_ent;
typedef struct {
    rt_attr_ic_ent e[4];
} rt_attr_ic;

enum { RT_SIC_EMPTY = 0, RT_SIC_FIELD = 1, RT_SIC_SHAPE_SET = 2, RT_SIC_SHAPE_ADD = 3 };
typedef struct {
    const rt_class *cls;
    uint64_t ep_shape;         /* ((uint64_t)epoch32 << 32) | shape_id */
    rt_shape *next_shape;
    int16_t offset;
    int16_t present_offset;
    uint8_t kind;
    uint8_t next;              /* 2-bit round-robin cursor stored in e[0].next */
    uint16_t _pad;
} rt_setattr_ic_ent;
typedef struct {
    rt_setattr_ic_ent e[4];
} rt_setattr_ic;

enum {
    RT_CIC_EMPTY = 0,
    RT_CIC_DIRECT = 1,
    RT_CIC_FUNC = 2,
    RT_CIC_NOBIND = 3,
    RT_CIC_CLASSMETHOD = 4,
    RT_CIC_SHAPE_SLOT = 5,
    RT_CIC_CLS_NOBIND = 6,
    RT_CIC_CLS_CLASSMETHOD = 7
};
typedef struct {
    const rt_class *cls;
    uint64_t ep_shape;         /* ((uint64_t)epoch32 << 32) | shape_id */
    const rt_func *fn;
    int16_t slot_idx;
    uint8_t kind;
    uint8_t next;              /* 2-bit round-robin cursor stored in e[0].next */
    uint32_t _pad;
} rt_call_ic_ent;
typedef struct {
    rt_call_ic_ent e[4];
} rt_call_ic;

rt_val rt_val_getattr_ic(rt_val o, const rt_name *name, rt_attr_ic *ic);
void rt_val_setattr_ic(rt_val o, const rt_name *name, rt_val v, rt_setattr_ic *ic);
rt_val rt_val_call_method_ic(rt_val recv, const rt_name *nm, rt_val *args, int64_t nargs, rt_call_ic *ic);
void rt_gc_register_ic_tables(rt_attr_ic *aic, size_t naic, rt_call_ic *cic, size_t ncic, rt_setattr_ic *sic, size_t nsic, const uint64_t *epoch_ptr);
void rt_gc_aic_dirty(rt_attr_ic *ic);
void rt_gc_cic_dirty(rt_call_ic *ic);
void rt_gc_sic_dirty(rt_setattr_ic *ic);

/* ---------- function values and calls ---------- */
typedef struct {
    rt_func **dst;
    rt_fn_ptr fn;
    const char *name;
    const char *pnames_packed;
    const rt_sig *sig;
    rt_val *defaults;
    int16_t nparams;
    int16_t ndefaults;
    uint16_t co_flags;
    uint8_t call_kind;
} rt_func_desc;
void rt_funcs_init(const rt_func_desc *descs, size_t n, rt_gc_mod_roots *roots);
void rt_class_define_descs(rt_class *c, const rt_func_desc *descs, size_t n, rt_gc_mod_roots *roots);
rt_func *rt_func_new(rt_val (*fn)(rt_val *args, int64_t nargs), const char *name, int64_t nparams, int64_t ndefaults, rt_val *defaults);
rt_func *rt_builtin_func_new(rt_val (*fn)(rt_val *args, int64_t nargs), const char *name);
rt_func *rt_func_new_pn(rt_val (*fn)(rt_val *args, int64_t nargs), const char *name, int64_t nparams, int64_t ndefaults, rt_val *defaults, const char *const *pnames);
rt_func *rt_func_new_sig(rt_val (*fn)(rt_val *args, int64_t nargs), const char *name, int64_t nparams, int64_t ndefaults, rt_val *defaults, const char *const *pnames, const rt_sig *sig);
rt_val rt_call_ex(rt_val f, rt_list *pos, rt_dict *kw);                 /* f(*xs, **d): pos is the evaluated positional list, kw the keyword dict (NULL: none) */
void rt_star_extend(rt_list *l, rt_val x);                               /* the `*x` of a call: TypeError: Value after * must be an iterable, not int */
void rt_dict_update_map(rt_dict *d, rt_val m);                           /* the `**m` of a dict display: a dict's entries in order, or m.keys() and m[key] of an instance; else TypeError: 'int' object is not a mapping */
void rt_print_file(rt_list *l, rt_str sep, rt_str end, rt_val file, rt_bool flush); /* print(*xs, file=f, flush=b): file None is stdout, else f.write(str) */
void rt_flush_stdout(void);
void rt_kwargs_merge(rt_dict *d, rt_val m, rt_val callee);              /* the `**m` of a call: TypeError: Value after ** must be a mapping, not int / keywords must be strings */
void rt_kwargs_set_c(rt_dict *d, const char *name, rt_val v, rt_val callee);   /* name=v of a call that also has `**`: TypeError: __main__.f() got multiple values for keyword argument 'a' */
/* Closures (docs/DESIGN.md "Closures, cells, decorators and descriptors"). A closure is an RT_T_FUNC value whose rt_func has_env: calling it
 * passes `env` (a tuple of cells and captured values) as an extra FIRST argument to fn, which the callers never count (nparams, pnames and the
 * defaults describe the visible parameters only). rt_closure_new(fn, env, defaults, qualname): fn is the function value of the lifted def (its first
 * parameter is the environment), defaults is a tuple holding the defaults of the last parameters, qualname the __qualname__ ("outer.<locals>.inner").
 * A cell is a one-item list; an item with tag RT_T_DUMMY is "not associated with a value". rt_cell_get raises NameError (free_var) or
 * UnboundLocalError with CPython's texts. */
rt_val rt_closure_new(rt_val fn, rt_val env, rt_val defaults, const char *qualname);
rt_val rt_cell_new(void);
rt_val rt_cell_get(rt_val cell, const char *name, int64_t free_var);
rt_val rt_cell_del(rt_val cell, const char *name, int64_t free_var);     /* `del x` of a captured variable: empties the cell, or the errors of rt_cell_get when it is empty */
rt_val rt_cell_set(rt_val cell, rt_val v);                               /* `(x := v)` of a captured variable: stores v in the cell and returns it */
/* Descriptors (runtime/rt_descr.inc): property(fget, fset, fdel, doc), classmethod(f), staticmethod(f). They are objects that live as class attributes;
 * the attribute protocol applies them (docs/DESIGN.md "Closures, cells, decorators and descriptors"). */
rt_val rt_property_new(rt_val fget, rt_val fset, rt_val fdel, rt_val doc);
rt_val rt_classmethod_new(rt_val fn);
rt_val rt_type_call3(rt_val name, rt_val bases, rt_val ns);                 /* type(name, bases, namespace): a class created at run time (runtime/rt_cls.inc) */
rt_val rt_cls_prepare(rt_val meta, rt_val name, rt_val bases, const char *const *kn, rt_val *kv, int64_t nkw); /* PEP 3115: winning metaclass + __prepare__ namespace as 2-tuple */
rt_val rt_cls_prepare_fn(void);                                             /* callable wrapper for rt_cls_prepare (for keyword / **kwargs calls) */
rt_bool rt_cls_ns_try(rt_val ns, const char *key, rt_val *out);             /* class-body LOAD_NAME lookup in ns: false on KeyError */
rt_val rt_cls_ns_req(rt_val ns, const char *key);                           /* class-body LOAD_NAME when no enclosing binding exists: NameError on KeyError */
rt_val rt_cls_ns_set(rt_val ns, const char *key, rt_val v);                 /* class-body walrus store ns[key] = v, returning v */
rt_val rt_super_call_v(rt_val cls, rt_val self, const rt_name *n, rt_val *args, int64_t nargs);   /* super(cls, self).n(args) with cls a class value */
rt_val rt_super_attr_v(rt_val cls, rt_val self, const rt_name *n);
rt_val rt_staticmethod_new(rt_val fn);
rt_val rt_bound_new(rt_val self, rt_val fn);                             /* o.m as a value (tag RT_T_BOUND) */
rt_val rt_super_call(rt_class *cls, rt_val self, const rt_name *n, rt_val *args, int64_t nargs);   /* super().n(args) in a method of cls */
rt_val rt_super_attr(rt_class *cls, rt_val self, const rt_name *n);     /* super().n as a value */
rt_val rt_super_new(rt_class *cls, rt_val self);                        /* first-class super(cls, self) object */
rt_val rt_super_new_v(rt_val cls, rt_val self);
/* special methods of user classes (rt_obj.inc): the generic operations of rt_val.inc call these for an RT_T_OBJ operand */
rt_bool rt_obj_special(rt_val o, const char *name, rt_val *args, int64_t nargs, rt_val *out);   /* o.__name__(args) found on the class; false when it has none */
rt_bool rt_obj_special_nm(rt_val o, const rt_name *name, rt_val *args, int64_t nargs, rt_val *out);
rt_bool rt_obj_binop(const char *m, const char *rm, rt_val a, rt_val b, rt_val *out);     /* a.m(b), then b.rm(a); false when both are absent or answer NotImplemented */
rt_bool rt_obj_binop_nm(const rt_name *m, const rt_name *rm, rt_val a, rt_val b, rt_val *out);
rt_bool rt_obj_cmp(const char *m, const char *rm, rt_val a, rt_val b, rt_val *out);       /* the same for == != < <= > >=: the reflected method is tried for operands of one class too (CPython's do_richcompare) */
rt_bool rt_obj_cmp_nm(const rt_name *m, const rt_name *rm, rt_val a, rt_val b, rt_val *out);
rt_val rt_not_implemented(void);                                         /* the NotImplemented singleton */
rt_val rt_ellipsis(void);                                                /* the Ellipsis singleton (`...`) */
rt_bool rt_is_ellipsis(rt_val v);
rt_val rt_slice_new(rt_val start, rt_val stop, rt_val step);             /* slice(start, stop, step) object */
rt_bool rt_val_is(rt_val a, rt_val b);                                   /* `a is b` for values that are not None literals */
void rt_class_init(rt_class *c);                                         /* the class statement of a hierarchy class: computes the MRO (TypeError for an inconsistent one) */
rt_val rt_class_set_names(rt_val cv);                                    /* call __set_name__(cls, name) on descriptor class attributes of a static class */
rt_val rt_call_kw(rt_val f, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw);   /* f(args, kn[0]=kv[0], ...): a function, bound method or class value */
extern rt_class rt_type_int, rt_type_float, rt_type_bool, rt_type_str, rt_type_list, rt_type_dict, rt_type_tuple, rt_type_set, rt_type_frozenset,
    rt_type_NoneType, rt_type_function, rt_type_method, rt_type_type, rt_type_range, rt_type_view, rt_type_frozendict, rt_type_object,
    rt_type_generic_alias, rt_type_view_values, rt_type_view_items, rt_type_union, rt_type_complex, rt_type_super, rt_type_slice, rt_type_sentinel,
    rt_type_code, rt_type_traceback, rt_type_frame;   /* the builtin types as class values */
rt_val rt_class_getitem(rt_val cls, rt_val key);                         /* C[key]: __class_getitem__, else types.GenericAlias for list, dict, tuple, set, frozenset and type */
#define object_cls rt_type_object                                        /* the runtime's own name for `object` */
rt_val rt_val_type(rt_val v);                                            /* type(v) */
rt_bool rt_issubclass(rt_val c, rt_val spec);                            /* issubclass(c, spec): spec a class or a tuple of classes */
rt_bool rt_is_not_impl_obj(rt_val v);                                    /* is v the NotImplemented singleton */
rt_bool rt_obj_truthy(rt_val o);                                         /* __bool__, else __len__, else true */
rt_int rt_obj_len(rt_val o);                                             /* __len__ */
rt_val rt_obj_getitem(rt_val o, rt_val i);  void rt_obj_setitem(rt_val o, rt_val i, rt_val v);  void rt_obj_delitem(rt_val o, rt_val i);
rt_bool rt_obj_contains(rt_val o, rt_val item);                          /* __contains__, else iteration */
int64_t rt_obj_hash(rt_val o, const char **bad);                         /* __hash__; *bad = the class name when the class is unhashable */
rt_iter rt_obj_iter(rt_val o);  rt_bool rt_obj_iter_next(rt_iter *it, rt_val *out);   /* __iter__ and __next__ */
rt_val rt_obj_call_method(rt_val recv, const rt_name *name, rt_val *args, int64_t nargs);   /* o.name(args): instance table, field, slot, class attribute; AttributeError else */
rt_val rt_obj_call_slot(rt_obj *o, rt_slot *s, rt_val *args, int64_t nargs);   /* o.m(args) through the class slot s of o's class (an instance table entry or a field of that name wins); args exclude the receiver */
/* rt_val_call also calls: a class value (construct hook or slot __init__), a bound method (self prepended); anything else is
 * TypeError: 'int' object is not callable (the instance's class name for an instance). */

/* ---------- module-level names: globals()[name] ---------- */
void rt_globals_register(const char *name, rt_val *slot, uint8_t *bound);
void rt_globals_register_mod(const char *name, rt_val *slot, uint8_t *bound, rt_gc_mod_roots *mod);
void rt_globals_register_class(const char *name, rt_class *c);      /* at the class statement: globals()['C'] is the class */   /* addressable name; bound == NULL: bound from now on; else *bound says whether the name is assigned */
rt_val rt_globals_get(rt_str name);                                      /* NameError: name 'x' is not defined */
void rt_globals_set(rt_str name, rt_val v);                              /* assigns (and binds) a registered name; an unknown name creates a new global */
rt_bool rt_globals_has(rt_str name);                                     /* registered and bound */
void rt_globals_del(rt_str name);                                        /* KeyError: 'x' when not bound; unbinds */
rt_val rt_globals_getitem(rt_val key);                                   /* globals()[key]: KeyError: 'x' */
void rt_globals_setitem(rt_val key, rt_val v);                           /* globals()[key] = v: key must be a str (else NotImplementedError) */
rt_bool rt_globals_contains(rt_val key);                                 /* key in globals() */
void rt_globals_delitem(rt_val key);                                     /* del globals()[key]: KeyError */
rt_dict *rt_globals_dict(void);                                          /* snapshot dict of globals() for Lib/third-party */

/* ---------- math (milestone 4, runtime/rt_math.inc: native core, port of CPython's C mathmodule.c) ---------- */

/* ======================= exceptions (milestone 5; runtime/rt_exc.inc; docs/DESIGN.md "Exceptions") =======================
 * An exception is an instance (RT_T_OBJ) of a class whose mro holds BaseException. The built-in hierarchy is the static classes
 * rt_exc_<Name> below (C in CPython too: Objects/exceptions.c). Every instance struct starts with struct rt_exc, so user classes
 * that derive from an exception have the same prefix. `raise` and every runtime error (rt_fail) throw with longjmp to the
 * innermost rt_try frame; without a frame the exception is uncaught: its last traceback line goes to stderr and the exit code is 1.
 * Generated code for `try`:   rt_try t; rt_try_push(&t);
 *                             if (RT_SETJMP(t.jb) == 0) { body; rt_try_pop(&t); }
 *                             else { rt_val exc = rt_try_caught(&t); ... handlers ... }
 * Code that never raises pays nothing: no frame is pushed outside a `try`. */
struct rt_exc { rt_obj hdr; rt_val args; rt_val cause; rt_val context; rt_val suppress; rt_val tb; };
#define RT_EXC_LIST(X) \
    X(Exception, BaseException) X(GeneratorExit, BaseException) X(SystemExit, BaseException) X(KeyboardInterrupt, BaseException) \
    X(StopIteration, Exception) X(StopAsyncIteration, Exception) X(ArithmeticError, Exception) X(AssertionError, Exception) \
    X(AttributeError, Exception) X(BufferError, Exception) X(EOFError, Exception) X(ImportError, Exception) X(LookupError, Exception) \
    X(MemoryError, Exception) X(NameError, Exception) X(OSError, Exception) X(ReferenceError, Exception) X(RuntimeError, Exception) \
    X(SyntaxError, Exception) X(SystemError, Exception) X(TypeError, Exception) X(ValueError, Exception) X(Warning, Exception) \
    X(FloatingPointError, ArithmeticError) X(OverflowError, ArithmeticError) X(ZeroDivisionError, ArithmeticError) \
    X(ModuleNotFoundError, ImportError) X(IndexError, LookupError) X(KeyError, LookupError) X(UnboundLocalError, NameError) \
    X(BlockingIOError, OSError) X(ChildProcessError, OSError) X(ConnectionError, OSError) X(FileExistsError, OSError) \
    X(FileNotFoundError, OSError) X(InterruptedError, OSError) X(IsADirectoryError, OSError) X(NotADirectoryError, OSError) \
    X(PermissionError, OSError) X(ProcessLookupError, OSError) X(TimeoutError, OSError) \
    X(BrokenPipeError, ConnectionError) X(ConnectionAbortedError, ConnectionError) X(ConnectionRefusedError, ConnectionError) \
    X(ConnectionResetError, ConnectionError) \
    X(NotImplementedError, RuntimeError) X(PythonFinalizationError, RuntimeError) X(RecursionError, RuntimeError) \
    X(IndentationError, SyntaxError) X(TabError, IndentationError) \
    X(UnicodeError, ValueError) X(UnicodeDecodeError, UnicodeError) X(UnicodeEncodeError, UnicodeError) X(UnicodeTranslateError, UnicodeError) \
    X(BytesWarning, Warning) X(DeprecationWarning, Warning) X(EncodingWarning, Warning) X(FutureWarning, Warning) X(ImportWarning, Warning) \
    X(PendingDeprecationWarning, Warning) X(ResourceWarning, Warning) X(RuntimeWarning, Warning) X(SyntaxWarning, Warning) \
    X(UnicodeWarning, Warning) X(UserWarning, Warning) \
    X(BaseExceptionGroup, BaseException) X(ExceptionGroup, BaseExceptionGroup)
extern rt_class rt_exc_BaseException;
#define RT_EXC_DECL(n, b) extern rt_class rt_exc_##n;
RT_EXC_LIST(RT_EXC_DECL)
#undef RT_EXC_DECL

/* The one platform branch left in the runtime. It names a libc function, not a compiler extension (the C compiler sees plain C11 either way).
 * The plain macOS setjmp saves the signal mask with a system call on every try: bench/setjmp_compare.py measured bench/micro_try_heavy.py at
 * 0.19 s with _setjmp against 8.09 s with setjmp (Apple clang 21, arm64, min of 15 interleaved runs), so _setjmp stays there.
 * glibc's and musl's setjmp already save no mask. _setjmp is POSIX/BSD, not ISO C11: docs/GAPS.md lists the choice as open. */
#if defined(__APPLE__)
#define RT_SETJMP(b) _setjmp(b)
#define RT_LONGJMP(b, v) _longjmp(b, v)
#else
#define RT_SETJMP(b) setjmp(b)
#define RT_LONGJMP(b, v) longjmp(b, v)
#endif
typedef struct rt_try { jmp_buf jb; struct rt_try *prev; int depth, nest, unpack, repr, locks, mod_frame; size_t sb; rt_val handled; } rt_try;
/* rt_try_top, rt_cur_exc, rt_handled are per-thread macros on rt_tls_get() */
void rt_exc_init(void);                  /* called by rt_init */
rt_val rt_exc_get_tb(rt_val exc);        /* materialize & return exc.__traceback__ (None or traceback object) */
void rt_try_push(rt_try *t);             /* saves the run-time state the runtime keeps (depth, nesting, string buffer, handled exception) */
static inline void rt_try_pop(rt_try *t) { rt_try_top = t->prev; }
rt_val rt_try_caught(rt_try *t);         /* after a throw: restores the state saved by the push and returns the exception */
static inline void rt_handler_enter(rt_val exc) { rt_handled = exc; }
static inline void rt_handler_exit(rt_try *t) { rt_handled = t->handled; }
_Noreturn void rt_raise_val(rt_val x);                    /* raise x: an exception instance, or an exception class (instantiated with no arguments) */
_Noreturn void rt_raise_from(rt_val x, rt_val cause);     /* raise x from cause; cause None suppresses the context */
_Noreturn void rt_reraise(void);                          /* bare `raise`: RuntimeError when nothing is being handled */
_Noreturn void rt_raise_again(rt_val exc);                /* resumes an exception after a `finally` body (the context is left alone) */
_Noreturn void rt_fail_key(rt_val key);                   /* KeyError(key): str(e) is repr(key) */
_Noreturn void rt_throw(const char *error_name, const char *message, int64_t len);   /* what rt_fail does: a new built-in exception with one str argument (none if len is 0) */
rt_bool rt_exc_match(rt_val exc, rt_class *c);            /* `except C` */
rt_bool rt_exc_match_val(rt_val exc, rt_val spec);        /* `except <expression>`: a class or a (nested) tuple of classes; TypeError otherwise */
rt_val rt_exc_make(rt_class *c, int64_t nargs, rt_val *args);   /* C(*args) for an exception class */
rt_bool rt_val_isinstance_val(rt_val v, rt_val spec);     /* isinstance(v, spec) with spec a class or a (nested) tuple of classes */

rt_float rt_math_const(int which);
rt_float rt_math_sqrt(rt_val x);
rt_float rt_math_fabs(rt_val x);
rt_float rt_math_lgamma(rt_val x);
rt_float rt_math_ulp(rt_val x);
rt_pint rt_math_floor(rt_val x);
rt_pint rt_math_ceil(rt_val x);
rt_pint rt_math_trunc(rt_val x);
rt_float rt_math_exp(rt_val x);
rt_float rt_math_log(rt_val x, int has_base, rt_val base);
rt_float rt_math_log2(rt_val x);
rt_float rt_math_log10(rt_val x);
rt_float rt_math_sin(rt_val x);
rt_float rt_math_cos(rt_val x);
rt_float rt_math_tan(rt_val x);
rt_float rt_math_sinh(rt_val x);
rt_float rt_math_cosh(rt_val x);
rt_float rt_math_tanh(rt_val x);
rt_float rt_math_asin(rt_val x);
rt_float rt_math_acos(rt_val x);
rt_float rt_math_atan(rt_val x);
rt_float rt_math_atan2(rt_val y, rt_val x);
rt_float rt_math_degrees(rt_val x);
rt_float rt_math_radians(rt_val x);
rt_bool rt_math_isnan(rt_val x);
rt_bool rt_math_isinf(rt_val x);
rt_bool rt_math_isfinite(rt_val x);
rt_bool rt_math_isclose(rt_val a, rt_val b, rt_val rel_tol, rt_val abs_tol);
rt_float rt_math_copysign(rt_val x, rt_val y);
rt_float rt_math_fmod(rt_val x, rt_val y);
rt_float rt_math_pow(rt_val x, rt_val y);
rt_tuple *rt_math_modf(rt_val x);
rt_tuple *rt_math_frexp(rt_val x);
rt_float rt_math_ldexp(rt_val x, rt_val i);
rt_float rt_math_hypot(int64_t n, const rt_val *args);
rt_float rt_math_dist(rt_val p, rt_val q);
rt_float rt_math_fsum(rt_val iterable);
rt_val rt_math_prod(rt_val iterable, rt_val start);
rt_pint rt_math_gcd(int64_t n, const rt_val *args);
rt_pint rt_math_lcm(int64_t n, const rt_val *args);
rt_pint rt_math_isqrt(rt_val n);
rt_pint rt_math_factorial(rt_val n);
rt_pint rt_math_comb(rt_val n, rt_val k);
rt_pint rt_math_perm(rt_val n, int has_k, rt_val k);

/* ======================= native cores (runtime/rt_core.inc and rt_core_*.inc; docs/DESIGN.md "Native cores") =======================
 * The modules that are C in CPython.  A native module is an object whose attributes are in its instance table; rt_native_attr("m", "x") is `m.x`
 * (AttributeError: module 'm' has no attribute 'x'), rt_native_module("m") is `import m` (ModuleNotFoundError when there is no such core).
 * A native class that a program class can derive from has a public instance struct, so that the compiler can reserve its bytes right after
 * the rt_obj header of the subclass: the native methods then work on the subclass instances. */
typedef struct { int index; uint32_t state[624]; } rt_mt_state;          /* _random.Random: the Mersenne Twister, index 624 = regenerate */
typedef struct { rt_obj hdr; rt_mt_state mt; } rt_random_obj;
typedef struct {
    rt_obj hdr;
    int fd_plus_1;          /* 0 = closed (-1); >= 1 = fd + 1 */
    int family;
    int type;
    int proto;
    int has_timeout;        /* 0 = blocking (None); 1 = timeout_sec */
    double timeout_sec;
} rt_socket_obj;
typedef struct {
    rt_obj hdr;
    void *ssl_ctx;          /* SSL_CTX* (opaque in rt.h so OpenSSL headers stay in rt_core_ssl.c) */
    int protocol;
    int check_hostname;
    unsigned int host_flags;
    rt_val sni_callback;
    rt_val msg_callback;
    rt_val keylog_filename;
    void *keylog_bio;
    unsigned char *alpn_protos;
    size_t alpn_protos_len;
    int post_handshake_auth;
} rt_ssl_ctx_obj;
extern rt_class rt_nc__random_Random;                                    /* _random.Random */
extern rt_class rt_nc__socket_socket;                                    /* _socket.socket */
extern rt_class rt_nc__ssl__SSLContext;                                  /* _ssl._SSLContext */
typedef struct rt_partial_obj {
    rt_obj hdr;
    rt_val fn;
    rt_val args;
    rt_val kw;
    int64_t phcount;
} rt_partial_obj;
extern rt_class rt_nc__functools_partial;                                /* _functools.partial */
extern rt_class rt_native_module_class;
rt_val rt_mod_new(rt_str name);
rt_val rt_mod_register(rt_str name);
rt_val rt_mod_register_meta(rt_str name, rt_str origin, rt_str pkg_dir, rt_str pkg_name);
void rt_mod_register_lazy(rt_str name, void (*init_fn)(void));
typedef struct { const char *name; void (*init_fn)(void); } rt_mod_reg_desc;
void rt_mod_register_batch(const rt_mod_reg_desc *mods, size_t n);
typedef struct { const char *name; const void *ptr; const rt_bool *flag; uint8_t kind; } rt_mod_export;
void rt_mod_export_apply(rt_val m, const rt_mod_export *exps, size_t n);
bool rt_mod_run_lazy(rt_str name, rt_val *out);
rt_val rt_native_module(const char *name);
rt_val rt_native_attr(const char *module, const char *attr);
rt_val rt_native_import_name(const char *module, const char *attr);    /* `from m import attr` of a native core: ImportError when m has no attr */
rt_val rt_native_import_star_name(const char *module, const char *attr); /* `from m import *`: returns dummy when a platform-specific constant is absent on this OS */
rt_bool rt_native_module_exists(const char *name);
rt_val rt_builtin_import_val(void);
rt_val rt_mod_global_get(const char *mod_name, const char *var_name);
void rt_mod_star_copy(rt_val dst, rt_val src);
rt_val rt_mod_star_get(const rt_val *mods, int64_t nmods, const char *name);
rt_list *rt_get_argv(void);
void rt_reg_mod__random(void);
void rt_reg_mod_itertools(void);
void rt_reg_mod_sys(void);
void rt_reg_mod_errno(void);
void rt_reg_mod_posix(void);
void rt_reg_mod_builtins(void);
void rt_reg_mod__weakref(void);
void rt_reg_mod__bisect(void);
void rt_reg_mod__sha2(void);
void rt_reg_mod__abc(void);
void rt_reg_mod__operator(void);
void rt_reg_mod__io(void);
void rt_reg_mod_time(void);
void rt_reg_mod__thread(void);
void rt_reg_mod_atexit(void);
void rt_reg_mod_gc(void);
void rt_reg_mod__collections(void);
void rt_reg_mod__sre(void);
void rt_reg_mod__types(void);
void rt_reg_mod__codecs(void);
void rt_reg_mod__eval(void);
void rt_reg_mod_cmath(void);
void rt_reg_mod__contextvars(void);
void rt_reg_mod__string(void);
void rt_reg_mod__imp(void);
void rt_reg_mod__signal(void);
void rt_reg_mod__opcode(void);
void rt_reg_mod__typing(void);
void rt_reg_mod__struct(void);
void rt_reg_mod__tokenize(void);
void rt_reg_mod_unicodedata(void);
void rt_reg_mod_array(void);
void rt_reg_mod__ast(void);
void rt_reg_mod__warnings(void);
void rt_reg_mod_marshal(void);
void rt_reg_mod__ctypes(void);
void rt_reg_mod__cffi_backend(void);
rt_val rt_cffi_load_ext(rt_str mod_name, rt_str so_path, rt_str init_sym);
void rt_reg_mod_select(void);
void rt_reg_mod__posixsubprocess(void);
void rt_reg_mod__socket(void);
void rt_reg_mod_termios(void);
void rt_reg_mod_fcntl(void);
void rt_reg_mod_binascii(void);
void rt_reg_mod__sqlite3(void);
void rt_reg_mod_pyexpat(void);
void rt_reg_mod_zlib(void);
void rt_reg_mod__bz2(void);
void rt_reg_mod__lzma(void);
void rt_reg_mod__ssl(void);
void rt_reg_mod__hashlib(void);
void rt_reg_mod__scproxy(void);
void rt_reg_mod__functools(void);
void rt_reg_mod_math(void);

/* ======================= generators (runtime/rt_gen.inc; docs/DESIGN.md "Generators") =======================
 * A generator function compiles to a factory and a resume function. The frame is `struct gf_N { rt_gen g; <the locals>; }` allocated with
 * rt_obj_new(&rt_gen_class, sizeof ...); the resume function returns 1 after storing the next value in *out (g->pc says where to go on) and
 * 0 when the body ended (*out = the return value). mode is RT_GEN_SEND (sent = the value of the yield), RT_GEN_THROW (sent = the exception)
 * or RT_GEN_CLOSE (GeneratorExit); generated code calls rt_gen_resume_check at the point where it resumes. */
#define RT_GEN_SEND 0
#define RT_GEN_THROW 1
#define RT_GEN_CLOSE 2
typedef struct rt_gen rt_gen;
struct rt_gen {
    rt_obj base;
    int (*resume)(rt_gen *g, int mode, rt_val sent, rt_val *out);
    int pc;                 /* where the body goes on: 0 = from the start */
    int state;              /* created, suspended, running, done */
    rt_val handled;         /* the generator's own `sys.exc_info()` */
    const char *name;       /* __qualname__ */
    int ag_hooks_inited;    /* async generator: firstiter/finalizer hooks initialized */
    rt_val ag_finalizer;    /* async generator: captured sys.get_asyncgen_hooks().finalizer */
    rt_val waiting;         /* currently delegated sub-iterator / awaitable (gi_yieldfrom / cr_await / ag_await) */
    rt_val frame_obj;       /* lazy frame object while not GEN_DONE */
    rt_val code_obj;        /* lazy code object */
    rt_val name_val;        /* __name__ override (RT_T_NONE: derive from name) */
    rt_val qual_val;        /* __qualname__ override (RT_T_NONE: derive from name) */
    int iter_coro;          /* 1 when created by a @types.coroutine generator (CO_ITERABLE_COROUTINE 0x100) */
};
extern rt_class rt_gen_class;
void rt_gen_init(rt_gen *g, int (*resume)(rt_gen *, int, rt_val, rt_val *), const char *name);
void rt_gen_init_props(void);
void rt_gen_resume_check(int mode, rt_val sent);
rt_bool rt_gen_yield_from(rt_iter *it, int mode, rt_val sent, rt_val *out);   /* one step of `yield from` (see rt_gen.inc) */
rt_val rt_iter_builtin(rt_val x, int has_sentinel, rt_val sentinel);   /* iter(x), iter(callable, sentinel) */
rt_val rt_iter_wrap(rt_iter it, int kind);                             /* enumerate / zip / reversed as a value (kind 0, 1, 2) */
rt_val rt_zip_val(void);                                               /* zip(*iterables, strict=False) as a callable value */
rt_val rt_min_val(void);                                               /* min(*args, key=None, default=...) as a callable value */
rt_val rt_max_val(void);                                               /* max(*args, key=None, default=...) as a callable value */
rt_val rt_with_enter(rt_val mgr);                                      /* with: mgr.__enter__() (TypeError when the protocol is missing) */
rt_val rt_match_args(rt_val cls, rt_val npos);                         /* match class pattern: validate & return cls.__match_args__ (None for self-match builtins) */
rt_val rt_interp(rt_val value, rt_val expr, rt_val conv, rt_val spec); /* PEP 750 t-string Interpolation (runtime/rt_tstr.inc) */
rt_val rt_template(rt_val strings_tup, rt_val interps_tup);            /* PEP 750 t-string Template (runtime/rt_tstr.inc) */
extern rt_class rt_coro_class, rt_agen_class;                          /* the classes `coroutine` and `async_generator` (runtime/rt_gen.inc) */
rt_iter rt_await_iter(rt_val x);                                       /* await x: the iterator the awaiting frame delegates to */
rt_val rt_agen_wrap(rt_val v);                                         /* `yield v` of an async generator: the value the driver unwraps */
rt_val rt_with_aenter(rt_val mgr);  rt_val rt_with_aexit(rt_val mgr, rt_val exc);  rt_val rt_with_aexit_none(rt_val mgr);   /* async with: the awaitables */
rt_val rt_aiter(rt_val x);  rt_val rt_anext(rt_val it);                /* async for: x.__aiter__() and it.__anext__() */
rt_bool rt_with_exit(rt_val mgr, rt_val exc);                          /* mgr.__exit__(type(exc), exc, None) is true: the exception is suppressed */
rt_val rt_with_exit_none(rt_val mgr);                                  /* mgr.__exit__(None, None, None) */
rt_val rt_next_builtin(rt_val it, int has_default, rt_val dflt);       /* next(it), next(it, default) */
rt_val rt_io_open_val(void);

/* Opt-in libpython bridge (--pybridge; runtime/rt_pybridge.c). Referenced only when compiled with --pybridge. */
void rt_pybridge_configure(const char *py_exe, const char *py_home, const char *const *paths, int64_t npaths);
rt_val rt_pybridge_import(rt_str mod_name);
rt_val rt_pybridge_from(rt_val mod, rt_str mod_name, rt_str attr_name);
rt_val rt_eval_fn_val(void);
rt_val rt_exec_fn_val(void);
rt_val rt_compile_fn_val(void);
extern rt_class rt_nc__io__IOBase, rt_nc__io__RawIOBase, rt_nc__io__BufferedIOBase, rt_nc__io__TextIOBase;
extern rt_class rt_nc_thread_local;
extern rt_class rt_nc__collections_deque, rt_nc__collections_defaultdict;
extern rt_class rt_nc__ast_AST;

#endif
