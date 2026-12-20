/* canopy runtime: minimal CPython C-API shim for precompiled CFFI 1.0 API-mode .so wheels.
 * Compiled WITHOUT -fvisibility=hidden and linked ONLY when _cffi_backend is active AND
 * --pybridge is NOT active (zero collision with real libpython; zero bytes in other binaries).
 * Plain ISO C11 only. */
#include "rt_internal.h"
#if defined(CANOPY_WITH_CFFI_BACKEND) && !defined(CANOPY_WITH_PYBRIDGE)
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct cffi_pyobj {
    int64_t ob_refcnt;
    void *ob_type;
    rt_val val;
    int32_t pool_slot;
} cffi_pyobj;

extern cffi_pyobj *rt_cffi_shim_box(rt_val v);
extern void rt_cffi_shim_dealloc(cffi_pyobj *o);
extern void rt_cffi_shim_set_err(const char *kind, const char *msg);
extern int rt_cffi_shim_has_err(void);
extern void rt_cffi_shim_clear_err(void);
extern cffi_pyobj *rt_cffi_shim_import_module(const char *name);
extern cffi_pyobj *rt_cffi_shim_call_method(cffi_pyobj *obj, const char *name, cffi_pyobj **args, int nargs);
extern int rt_cffi_shim_unpack_tuple(cffi_pyobj *tup, const char *name, int64_t min_n, int64_t max_n, cffi_pyobj **out, int64_t *got_out);
extern double rt_cffi_shim_as_double(cffi_pyobj *o);
extern long long rt_cffi_shim_as_i64(cffi_pyobj *o);
extern unsigned long long rt_cffi_shim_as_u64(cffi_pyobj *o);
extern cffi_pyobj *rt_cffi_shim_new_i64(long long v);
extern cffi_pyobj *rt_cffi_shim_new_u64(unsigned long long v);
extern cffi_pyobj *rt_cffi_shim_new_f64(double v);
extern cffi_pyobj *rt_cffi_shim_new_str(const char *s);
extern cffi_pyobj *rt_cffi_shim_none(void);
extern cffi_pyobj *rt_cffi_shim_bool(int v);
extern void *rt_cffi_shim_save(void);
extern void rt_cffi_shim_restore(void *state);

/* Immortal None (low 32 bits of ob_refcnt negative -> CPython 3.12+ immortal; the .so never frees it). */
cffi_pyobj _Py_NoneStruct = { 0xFFFFFFFFLL, NULL, RT_VAL_NONE_INIT, -1 };

void rt_cffi_shim_anchor(void)
{
    _Py_NoneStruct.val = rt_val_none();
}

void _Py_Dealloc(cffi_pyobj *o)
{
    if (!o || o->pool_slot < 0) return;
    rt_cffi_shim_dealloc(o);
}

void *PyObject_Malloc(size_t n) { return malloc(n ? n : 1u); }
void *PyObject_Calloc(size_t nelem, size_t elsize) { size_t sz = nelem * elsize; return calloc(1u, sz ? sz : 1u); }
void *PyObject_Realloc(void *p, size_t n) { return realloc(p, n ? n : 1u); }
void PyObject_Free(void *p) { free(p); }

cffi_pyobj *PyImport_ImportModule(const char *name) { return rt_cffi_shim_import_module(name); }

cffi_pyobj *PyObject_CallMethod(cffi_pyobj *obj, const char *name, const char *format, ...)
{
    cffi_pyobj *args[16];
    int nargs = 0;
    if (format && format[0] != '\0') {
        va_list ap;
        va_start(ap, format);
        for (const char *p = format; *p && nargs < 16; p++) {
            if (*p == 'O' || *p == 'N') {
                args[nargs++] = va_arg(ap, cffi_pyobj *);
            } else if (*p == 's' || *p == 'z') {
                const char *s = va_arg(ap, const char *);
                args[nargs++] = s ? rt_cffi_shim_new_str(s) : rt_cffi_shim_none();
            } else if (*p == 'i') {
                args[nargs++] = rt_cffi_shim_new_i64((long long)va_arg(ap, int));
            } else if (*p == 'l' || *p == 'n') {
                args[nargs++] = rt_cffi_shim_new_i64((long long)va_arg(ap, long));
            } else if (*p == 'd') {
                args[nargs++] = rt_cffi_shim_new_f64(va_arg(ap, double));
            }
        }
        va_end(ap);
    }
    return rt_cffi_shim_call_method(obj, name, args, nargs);
}

int PyArg_UnpackTuple(cffi_pyobj *args, const char *name, int64_t min_n, int64_t max_n, ...)
{
    cffi_pyobj *slots[64];
    int64_t got = 0;
    if (max_n > 64) {
        rt_cffi_shim_set_err("SystemError", "too many arguments in PyArg_UnpackTuple");
        return 0;
    }
    if (!rt_cffi_shim_unpack_tuple(args, name, min_n, max_n, slots, &got)) return 0;
    va_list ap;
    va_start(ap, max_n);
    for (int64_t i = 0; i < max_n; i++) {
        cffi_pyobj **dst = va_arg(ap, cffi_pyobj **);
        if (i < got && dst) *dst = slots[i];
    }
    va_end(ap);
    return 1;
}

cffi_pyobj *PyBool_FromLong(long v) { return rt_cffi_shim_bool(v != 0); }
cffi_pyobj *PyLong_FromLong(long v) { return rt_cffi_shim_new_i64((long long)v); }
cffi_pyobj *PyLong_FromUnsignedLong(unsigned long v) { return rt_cffi_shim_new_u64((unsigned long long)v); }
cffi_pyobj *PyLong_FromLongLong(long long v) { return rt_cffi_shim_new_i64(v); }
cffi_pyobj *PyLong_FromUnsignedLongLong(unsigned long long v) { return rt_cffi_shim_new_u64(v); }
cffi_pyobj *PyLong_FromSsize_t(int64_t v) { return rt_cffi_shim_new_i64((long long)v); }
cffi_pyobj *PyLong_FromSize_t(size_t v) { return rt_cffi_shim_new_u64((unsigned long long)v); }
cffi_pyobj *PyLong_FromVoidPtr(void *p) { return rt_cffi_shim_new_u64((unsigned long long)(uintptr_t)p); }
long PyLong_AsLong(cffi_pyobj *o) { return (long)rt_cffi_shim_as_i64(o); }
unsigned long PyLong_AsUnsignedLong(cffi_pyobj *o) { return (unsigned long)rt_cffi_shim_as_u64(o); }
long long PyLong_AsLongLong(cffi_pyobj *o) { return rt_cffi_shim_as_i64(o); }
unsigned long long PyLong_AsUnsignedLongLong(cffi_pyobj *o) { return rt_cffi_shim_as_u64(o); }
void *PyLong_AsVoidPtr(cffi_pyobj *o) { return (void *)(uintptr_t)rt_cffi_shim_as_u64(o); }
cffi_pyobj *PyFloat_FromDouble(double v) { return rt_cffi_shim_new_f64(v); }
double PyFloat_AsDouble(cffi_pyobj *o) { return rt_cffi_shim_as_double(o); }

cffi_pyobj *PyErr_Occurred(void) { return rt_cffi_shim_has_err() ? &_Py_NoneStruct : NULL; }
void PyErr_Clear(void) { rt_cffi_shim_clear_err(); }
void PyErr_SetString(cffi_pyobj *exc, const char *msg)
{
    (void)exc;
    rt_cffi_shim_set_err("RuntimeError", msg ? msg : "error");
}

cffi_pyobj *PyErr_Format(cffi_pyobj *exc, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    (void)exc;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt ? fmt : "error", ap);
    va_end(ap);
    rt_cffi_shim_set_err("RuntimeError", buf);
    return NULL;
}

void *PyEval_SaveThread(void) { return rt_cffi_shim_save(); }
void PyEval_RestoreThread(void *state) { rt_cffi_shim_restore(state); }

void Py_FatalError(const char *msg)
{
    fprintf(stderr, "Fatal CFFI error: %s\n", msg ? msg : "unknown");
    abort();
}
#else
typedef int rt_core_cffi_shim_unused_tu;
#endif
