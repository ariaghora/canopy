/* canopy runtime: opt-in libpython bridge implementation (--pybridge).
 * Included by runtime/rt_pybridge.c only when CANOPY_WITH_PYBRIDGE is defined.
 *
 * Thread-safety invariant:
 *   CPython is initialized lazily on first bridge use (with install_signal_handlers=0 / Py_InitializeEx(0))
 *   followed immediately by PyEval_SaveThread(). Every CPython C-API call -- including GC finalizer
 *   Py_DECREF -- is bracketed by PyGILState_Ensure() / PyGILState_Release(), and Canopy exceptions
 *   (longjmp via rt_raise_val / rt_fail) are NEVER raised while holding the GIL. */

#if defined(__unix__) || defined(__APPLE__)
#include <pthread.h>
static pthread_mutex_t pyb_init_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t pyb_list_mu = PTHREAD_MUTEX_INITIALIZER;
#define PYB_LOCK(m)   pthread_mutex_lock(&(m))
#define PYB_UNLOCK(m) pthread_mutex_unlock(&(m))
#else
#define PYB_LOCK(m)   ((void)0)
#define PYB_UNLOCK(m) ((void)0)
#endif

/* ---------- GC-tracked PyObject* handle ---------- */

struct rt_pyobj {
    PyObject *py;
    struct rt_pyobj *prev;
    struct rt_pyobj *next;
};

static rt_pyobj *pyb_live_head;
static PyObject **pyb_dead_arr;
static size_t pyb_dead_len;
static size_t pyb_dead_cap;

/* ---------- Canopy callable proxy rooted for GC ---------- */

typedef struct pyb_cb_root {
    rt_val fn;
    struct pyb_cb_root *prev;
    struct pyb_cb_root *next;
} pyb_cb_root;

static pyb_cb_root *pyb_cb_head;

typedef struct pyb_exc_cls_entry {
    PyTypeObject *py_type;
    rt_class cls;
    rt_class *bases[1];
    rt_slot slots[1];
    char *name_copy;
    struct pyb_exc_cls_entry *next;
} pyb_exc_cls_entry;

static pyb_exc_cls_entry *pyb_exc_cls_head;

typedef struct {
    PyObject_HEAD
    pyb_cb_root *root;
} CanopyCallableObject;

typedef struct {
    PyObject_HEAD
    PyObject *dict;
    pyb_cb_root *root;
} CanopyInstObject;

typedef struct pyb_cls_cache_ent {
    rt_class *cls;
    PyObject *py_type;
} pyb_cls_cache_ent;

static pyb_cls_cache_ent *pyb_cls_cache;
static size_t pyb_cls_cache_len;
static size_t pyb_cls_cache_cap;

/* Per-call container identity map (guarded by GIL; saved/cleared across callback releases).
 * Preserves dict/list/object identity across CPython calls (e.g. pydantic_core._schema_gather). */
typedef struct pyb_alias_ent {
    void *rt_ptr;
    PyObject *py_obj;
    rt_val orig;
} pyb_alias_ent;

typedef struct pyb_alias_ctx {
    struct pyb_alias_ctx *prev;
    pyb_alias_ent *ents;
    size_t len;
    size_t cap;
} pyb_alias_ctx;

static pyb_alias_ctx *pyb_cur_alias;

/* ---------- configuration & lazy initialization state ---------- */

static int pyb_inited;
static int pyb_hooks_registered;
static PyThreadState *pyb_main_tstate;
static const char *pyb_cfg_exe;
static const char *pyb_cfg_home;
static const char *const *pyb_cfg_paths;
static int64_t pyb_cfg_npaths;

static const rt_pybridge_ops_t pyb_ops_table;
static PyTypeObject CanopyCallableType;
static PyTypeObject CanopyMetaType;
static PyTypeObject CanopyInstType;

static rt_val pyb_py_to_rt(PyObject *obj, int depth);
static PyObject *pyb_rt_to_py(rt_val v, int depth);
static _Noreturn void pyb_raise_from_pyerr(PyGILState_STATE gstate);

/* ---------- GC sweep & root hooks ---------- */

static void pyb_gc_mark_roots(void)
{
    PYB_LOCK(pyb_list_mu);
    for (pyb_cb_root *r = pyb_cb_head; r; r = r->next) {
        rt_gc_scan_range(&r->fn, sizeof r->fn);
    }
    for (pyb_exc_cls_entry *e = pyb_exc_cls_head; e; e = e->next) {
        if (e->cls.mro) rt_gc_scan_range(&e->cls.mro, sizeof e->cls.mro);
        if (e->cls.extra) rt_gc_scan_range(&e->cls.extra, sizeof e->cls.extra);
    }
    PYB_UNLOCK(pyb_list_mu);
}

/* Phase 3 GC sweep hook (runs while gc_collecting==1): MUST NOT call any CPython API.
 * Unlinks unreachable rt_pyobj handles and queues their PyObject* pointers for Phase 5 Py_DECREF. */
static void pyb_gc_sweep(void)
{
    PYB_LOCK(pyb_list_mu);
    rt_pyobj *h = pyb_live_head;
    while (h) {
        rt_pyobj *nxt = h->next;
        if (!rt_gc_is_marked(h)) {
            if (h->prev) h->prev->next = nxt;
            else pyb_live_head = nxt;
            if (nxt) nxt->prev = h->prev;
            h->prev = NULL;
            h->next = NULL;
            if (h->py) {
                if (pyb_dead_len == pyb_dead_cap) {
                    size_t ncap = pyb_dead_cap ? pyb_dead_cap * 2u : 64u;
                    PyObject **na = (PyObject **)realloc(pyb_dead_arr, ncap * sizeof *na);
                    if (na) {
                        pyb_dead_arr = na;
                        pyb_dead_cap = ncap;
                    }
                }
                if (pyb_dead_len < pyb_dead_cap) {
                    pyb_dead_arr[pyb_dead_len++] = h->py;
                }
                h->py = NULL;
            }
        }
        h = nxt;
    }
    PYB_UNLOCK(pyb_list_mu);
}

/* Phase 5 post-GC finalizer: drains queued PyObject* refs under a single GIL acquire. */
static void pyb_drain_dead(void)
{
    if (!pyb_inited) return;
    PYB_LOCK(pyb_list_mu);
    if (pyb_dead_len == 0) {
        PYB_UNLOCK(pyb_list_mu);
        return;
    }
    size_t n = pyb_dead_len;
    PyObject **batch = (PyObject **)malloc(n * sizeof *batch);
    if (!batch) {
        PYB_UNLOCK(pyb_list_mu);
        return;
    }
    memcpy(batch, pyb_dead_arr, n * sizeof *batch);
    pyb_dead_len = 0;
    PYB_UNLOCK(pyb_list_mu);

    PyGILState_STATE gstate = PyGILState_Ensure();
    for (size_t i = 0; i < n; i++) {
        Py_DECREF(batch[i]);
    }
    PyGILState_Release(gstate);
    free(batch);
}

static void pyb_shutdown(void)
{
    if (!pyb_inited) return;
    pyb_drain_dead();
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *out = PySys_GetObject("stdout");
    if (out) {
        PyObject *r = PyObject_CallMethod(out, "flush", NULL);
        Py_XDECREF(r);
        PyErr_Clear();
    }
    PyObject *err = PySys_GetObject("stderr");
    if (err) {
        PyObject *r = PyObject_CallMethod(err, "flush", NULL);
        Py_XDECREF(r);
        PyErr_Clear();
    }
    PyGILState_Release(gstate);
}

/* Wrap a PyObject* (steals a reference) into a GC-tracked rt_pyobj handle. */
static rt_val pyb_wrap_steal(PyObject *obj)
{
    rt_pyobj *h = (rt_pyobj *)rt_alloc_atomic(sizeof *h);
    h->py = obj;
    PYB_LOCK(pyb_list_mu);
    h->prev = NULL;
    h->next = pyb_live_head;
    if (pyb_live_head) pyb_live_head->prev = h;
    pyb_live_head = h;
    PYB_UNLOCK(pyb_list_mu);
    return rt_val_pyobj_val(h);
}

static rt_val pyb_wrap_borrow(PyObject *obj)
{
    Py_INCREF(obj);
    return pyb_wrap_steal(obj);
}

/* ---------- string helpers (copy into GC-managed memory) ---------- */

static rt_str pyb_copy_str(const char *s, int64_t len)
{
    char *buf = (char *)rt_alloc_atomic((size_t)len + 1u);
    if (len > 0) memcpy(buf, s, (size_t)len);
    buf[len] = '\0';
    rt_str r;
    r.p = buf;
    r.len = len;
    return r;
}

static rt_str pyb_py_to_rt_str(PyObject *u)
{
    Py_ssize_t len = 0;
    const char *s = PyUnicode_AsUTF8AndSize(u, &len);
    if (!s) return RT_STR("");
    return pyb_copy_str(s, (int64_t)len);
}

/* ---------- CanopyCallableObject (callback proxy for passing Canopy functions to Python) ---------- */

static void pyb_cb_dealloc(PyObject *self_obj)
{
    CanopyCallableObject *self = (CanopyCallableObject *)self_obj;
    if (self->root) {
        PYB_LOCK(pyb_list_mu);
        pyb_cb_root *r = self->root;
        if (r->prev) r->prev->next = r->next;
        else pyb_cb_head = r->next;
        if (r->next) r->next->prev = r->prev;
        PYB_UNLOCK(pyb_list_mu);
        free(r);
        self->root = NULL;
    }
    Py_TYPE(self_obj)->tp_free(self_obj);
}

static PyObject *pyb_exc_class_for_name(const char *name)
{
    if (!name) return PyExc_RuntimeError;
    if (strcmp(name, "ValueError") == 0) return PyExc_ValueError;
    if (strcmp(name, "TypeError") == 0) return PyExc_TypeError;
    if (strcmp(name, "IndexError") == 0) return PyExc_IndexError;
    if (strcmp(name, "KeyError") == 0) return PyExc_KeyError;
    if (strcmp(name, "AttributeError") == 0) return PyExc_AttributeError;
    if (strcmp(name, "ZeroDivisionError") == 0) return PyExc_ZeroDivisionError;
    if (strcmp(name, "OverflowError") == 0) return PyExc_OverflowError;
    if (strcmp(name, "FloatingPointError") == 0) return PyExc_FloatingPointError;
    if (strcmp(name, "ArithmeticError") == 0) return PyExc_ArithmeticError;
    if (strcmp(name, "RuntimeError") == 0) return PyExc_RuntimeError;
    if (strcmp(name, "NotImplementedError") == 0) return PyExc_NotImplementedError;
    if (strcmp(name, "RecursionError") == 0) return PyExc_RecursionError;
    if (strcmp(name, "ImportError") == 0) return PyExc_ImportError;
    if (strcmp(name, "ModuleNotFoundError") == 0) return PyExc_ModuleNotFoundError;
    if (strcmp(name, "NameError") == 0) return PyExc_NameError;
    if (strcmp(name, "UnboundLocalError") == 0) return PyExc_UnboundLocalError;
    if (strcmp(name, "OSError") == 0) return PyExc_OSError;
    if (strcmp(name, "FileNotFoundError") == 0) return PyExc_FileNotFoundError;
    if (strcmp(name, "FileExistsError") == 0) return PyExc_FileExistsError;
    if (strcmp(name, "PermissionError") == 0) return PyExc_PermissionError;
    if (strcmp(name, "LookupError") == 0) return PyExc_LookupError;
    if (strcmp(name, "AssertionError") == 0) return PyExc_AssertionError;
    if (strcmp(name, "MemoryError") == 0) return PyExc_MemoryError;
    if (strcmp(name, "EOFError") == 0) return PyExc_EOFError;
    if (strcmp(name, "StopIteration") == 0) return PyExc_StopIteration;
    if (strcmp(name, "StopAsyncIteration") == 0) return PyExc_StopAsyncIteration;
    if (strcmp(name, "BufferError") == 0) return PyExc_BufferError;
    if (strcmp(name, "SystemError") == 0) return PyExc_SystemError;
    if (strcmp(name, "SyntaxError") == 0) return PyExc_SyntaxError;
    if (strcmp(name, "SystemExit") == 0) return PyExc_SystemExit;
    if (strcmp(name, "KeyboardInterrupt") == 0) return PyExc_KeyboardInterrupt;
    if (strcmp(name, "Exception") == 0) return PyExc_Exception;
    if (strcmp(name, "BaseException") == 0) return PyExc_BaseException;
    return PyExc_RuntimeError;
}

static pyb_cb_root *pyb_cb_root_new(rt_val fn)
{
    pyb_cb_root *r = (pyb_cb_root *)malloc(sizeof *r);
    if (!r) return NULL;
    r->fn = fn;
    PYB_LOCK(pyb_list_mu);
    r->prev = NULL;
    r->next = pyb_cb_head;
    if (pyb_cb_head) pyb_cb_head->prev = r;
    pyb_cb_head = r;
    PYB_UNLOCK(pyb_list_mu);
    return r;
}

static void pyb_cb_root_free(pyb_cb_root *r)
{
    if (!r) return;
    PYB_LOCK(pyb_list_mu);
    if (r->prev) r->prev->next = r->next;
    else pyb_cb_head = r->next;
    if (r->next) r->next->prev = r->prev;
    PYB_UNLOCK(pyb_list_mu);
    free(r);
}

static void pyb_alias_push(pyb_alias_ctx *ctx)
{
    ctx->prev = pyb_cur_alias;
    ctx->ents = NULL;
    ctx->len = 0;
    ctx->cap = 0;
    pyb_cur_alias = ctx;
}

static void pyb_alias_pop(pyb_alias_ctx *ctx)
{
    pyb_cur_alias = ctx->prev;
    free(ctx->ents);
    ctx->ents = NULL;
    ctx->len = 0;
    ctx->cap = 0;
}

static void pyb_sync_inst_to_rt(CanopyInstObject *inst, rt_obj *ro, int depth)
{
    if (!inst || !ro || !inst->dict || !PyDict_Check(inst->dict) || depth > 32) return;
    PyObject *k, *v;
    Py_ssize_t pos = 0;
    while (PyDict_Next(inst->dict, &pos, &k, &v)) {
        Py_ssize_t klen = 0;
        const char *ks = PyUnicode_AsUTF8AndSize(k, &klen);
        if (!ks) { PyErr_Clear(); continue; }
        rt_str kcopy = pyb_copy_str(ks, (int64_t)klen);
        const rt_name *nm = rt_name_intern(kcopy);
        rt_val cv = pyb_py_to_rt(v, depth + 1);
        rt_obj_extra_put(ro, nm, cv);
    }
}

static void pyb_alias_sync_and_pop(pyb_alias_ctx *ctx)
{
    for (size_t i = 0; i < ctx->len; i++) {
        PyObject *po = ctx->ents[i].py_obj;
        if (po && PyObject_TypeCheck(po, &CanopyInstType) && rt_val_is_obj(ctx->ents[i].orig)) {
            pyb_sync_inst_to_rt((CanopyInstObject *)po, rt_val_obj_ptr(ctx->ents[i].orig), 0);
        }
    }
    pyb_alias_pop(ctx);
}

static PyObject *pyb_alias_find_rt(void *rt_ptr)
{
    if (!pyb_cur_alias || !rt_ptr) return NULL;
    for (size_t i = 0; i < pyb_cur_alias->len; i++) {
        if (pyb_cur_alias->ents[i].rt_ptr == rt_ptr) {
            PyObject *o = pyb_cur_alias->ents[i].py_obj;
            Py_INCREF(o);
            return o;
        }
    }
    return NULL;
}

static void pyb_alias_record(void *rt_ptr, PyObject *py_obj, rt_val orig)
{
    if (!pyb_cur_alias || !rt_ptr || !py_obj) return;
    if (pyb_cur_alias->len >= pyb_cur_alias->cap) {
        size_t ncap = pyb_cur_alias->cap ? pyb_cur_alias->cap * 2 : 16;
        pyb_alias_ent *ne = (pyb_alias_ent *)realloc(pyb_cur_alias->ents, ncap * sizeof *ne);
        if (!ne) return;
        pyb_cur_alias->ents = ne;
        pyb_cur_alias->cap = ncap;
    }
    pyb_cur_alias->ents[pyb_cur_alias->len].rt_ptr = rt_ptr;
    pyb_cur_alias->ents[pyb_cur_alias->len].py_obj = py_obj;
    pyb_cur_alias->ents[pyb_cur_alias->len].orig = orig;
    pyb_cur_alias->len++;
}

static int pyb_alias_find_py(PyObject *py_obj, rt_val *out)
{
    if (!pyb_cur_alias || !py_obj) return 0;
    for (size_t i = 0; i < pyb_cur_alias->len; i++) {
        if (pyb_cur_alias->ents[i].py_obj == py_obj) {
            *out = pyb_cur_alias->ents[i].orig;
            return 1;
        }
    }
    return 0;
}

static PyObject *pyb_call_rt_val(rt_val fn, PyObject *args, PyObject *kwargs);

static PyObject *pyb_cb_call(PyObject *self_obj, PyObject *args, PyObject *kwargs)
{
    CanopyCallableObject *self = (CanopyCallableObject *)self_obj;
    rt_val fn = self->root ? self->root->fn : rt_val_none();
    return pyb_call_rt_val(fn, args, kwargs);
}

static PyObject *pyb_call_rt_val(rt_val fn, PyObject *args, PyObject *kwargs)
{
    Py_ssize_t npos = PyTuple_GET_SIZE(args);
    rt_val pbuf[16];
    rt_val *cpos = npos <= 16 ? pbuf : (rt_val *)rt_alloc((size_t)npos * sizeof(rt_val));
    for (Py_ssize_t i = 0; i < npos; i++) {
        cpos[i] = pyb_py_to_rt(PyTuple_GET_ITEM(args, i), 0);
    }
    Py_ssize_t nkw = kwargs ? PyDict_Size(kwargs) : 0;
    const char *kn_buf[16];
    rt_val kv_buf[16];
    const char **kn = nkw <= 16 ? kn_buf : (const char **)rt_alloc((size_t)nkw * sizeof(char *));
    rt_val *kv = nkw <= 16 ? kv_buf : (rt_val *)rt_alloc((size_t)nkw * sizeof(rt_val));
    if (nkw > 0) {
        PyObject *k, *v;
        Py_ssize_t pos = 0, idx = 0;
        while (PyDict_Next(kwargs, &pos, &k, &v)) {
            Py_ssize_t klen = 0;
            const char *ks = PyUnicode_AsUTF8AndSize(k, &klen);
            if (!ks) return NULL;
            rt_str copied = pyb_copy_str(ks, (int64_t)klen);
            kn[idx] = copied.p;
            kv[idx] = pyb_py_to_rt(v, 0);
            idx++;
        }
    }

    /* Release the GIL while executing native Canopy callback code so re-entrant
     * bridge calls and concurrent Canopy threads never deadlock. */
    pyb_alias_ctx *saved_alias = pyb_cur_alias;
    pyb_cur_alias = NULL;
    PyThreadState *saved = PyEval_SaveThread();
    rt_val res = rt_val_none();
    rt_val caught = rt_val_none();
    int had_exc = 0;
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        res = (nkw > 0) ? rt_call_kw(fn, cpos, (int64_t)npos, kn, kv, (int64_t)nkw)
                        : rt_val_call(fn, cpos, (int64_t)npos);
        rt_try_pop(&t);
    } else {
        caught = rt_try_caught(&t);
        had_exc = 1;
    }
    PyEval_RestoreThread(saved);
    pyb_cur_alias = saved_alias;

    if (had_exc) {
        /* If this Canopy exception originated from Python, re-raise the original Python exception. */
        rt_val orig = rt_val_getattr_default(caught, rt_name_c("__canopy_pyexc__"), rt_val_none());
        if (rt_val_is_pyobj(orig) && rt_val_pyobj_ptr(orig)->py) {
            PyObject *pe = rt_val_pyobj_ptr(orig)->py;
            PyErr_SetObject((PyObject *)Py_TYPE(pe), pe);
            return NULL;
        }
        const char *ename = rt_val_is_obj(caught) && rt_val_obj_ptr(caught)->cls
                            ? rt_val_obj_ptr(caught)->cls->name : "RuntimeError";
        rt_str emsg = rt_val_to_str(caught);
        PyObject *py_exc_cls = pyb_exc_class_for_name(ename);
        PyObject *py_msg = PyUnicode_FromStringAndSize(emsg.p, (Py_ssize_t)emsg.len);
        if (py_msg) {
            PyErr_SetObject(py_exc_cls, py_msg);
            Py_DECREF(py_msg);
        } else {
            PyErr_SetString(py_exc_cls, "");
        }
        return NULL;
    }
    return pyb_rt_to_py(res, 0);
}

static PyTypeObject CanopyCallableType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "canopy.CallableProxy",
    .tp_basicsize = sizeof(CanopyCallableObject),
    .tp_dealloc = pyb_cb_dealloc,
    .tp_call = pyb_cb_call,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_doc = "Proxy wrapping a native Canopy callable for CPython",
};

static PyObject *pyb_make_callback_proxy(rt_val fn)
{
    CanopyCallableObject *obj = PyObject_New(CanopyCallableObject, &CanopyCallableType);
    if (!obj) return NULL;
    pyb_cb_root *r = pyb_cb_root_new(fn);
    if (!r) {
        Py_DECREF(obj);
        return PyErr_NoMemory();
    }
    obj->root = r;
    return (PyObject *)obj;
}

static rt_class *pyb_cls_cache_find_py(PyObject *py_type)
{
    for (size_t i = 0; i < pyb_cls_cache_len; i++) {
        if (pyb_cls_cache[i].py_type == py_type) return pyb_cls_cache[i].cls;
    }
    return NULL;
}

static PyObject *pyb_cls_cache_find_rt(rt_class *c)
{
    for (size_t i = 0; i < pyb_cls_cache_len; i++) {
        if (pyb_cls_cache[i].cls == c) return pyb_cls_cache[i].py_type;
    }
    return NULL;
}

static PyObject *pyb_meta_call(PyObject *self_obj, PyObject *args, PyObject *kwargs)
{
    rt_class *c = pyb_cls_cache_find_py(self_obj);
    if (c) return pyb_call_rt_val(rt_val_class(c), args, kwargs);
    return PyType_Type.tp_call(self_obj, args, kwargs);
}

static PyObject *pyb_meta_getattro(PyObject *self_obj, PyObject *name)
{
    PyObject *res = PyType_Type.tp_getattro(self_obj, name);
    if (res || !PyErr_ExceptionMatches(PyExc_AttributeError)) return res;
    rt_class *c = pyb_cls_cache_find_py(self_obj);
    if (!c) return NULL;
    Py_ssize_t klen = 0;
    const char *ks = PyUnicode_AsUTF8AndSize(name, &klen);
    if (!ks) return NULL;
    PyErr_Clear();
    rt_str kcopy = pyb_copy_str(ks, (int64_t)klen);
    const rt_name *nm = rt_name_intern(kcopy);
    rt_val miss = rt_val_dummy();
    rt_val out = miss;
    int had_exc = 0;
    rt_val caught = rt_val_none();
    pyb_alias_ctx *saved_alias = pyb_cur_alias;
    pyb_cur_alias = NULL;
    PyThreadState *saved = PyEval_SaveThread();
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        out = rt_val_getattr_default(rt_val_class(c), nm, miss);
        rt_try_pop(&t);
    } else {
        caught = rt_try_caught(&t);
        had_exc = 1;
    }
    PyEval_RestoreThread(saved);
    pyb_cur_alias = saved_alias;
    if (had_exc) {
        const char *ename = rt_val_is_obj(caught) && rt_val_obj_ptr(caught)->cls ? rt_val_obj_ptr(caught)->cls->name : "RuntimeError";
        rt_str emsg = rt_val_to_str(caught);
        PyObject *pe = pyb_exc_class_for_name(ename);
        PyObject *ps = PyUnicode_FromStringAndSize(emsg.p ? emsg.p : "", (Py_ssize_t)emsg.len);
        if (ps) { PyErr_SetObject(pe, ps); Py_DECREF(ps); } else { PyErr_SetString(pe, ""); }
        return NULL;
    }
    if (rt_val_is_dummy(out)) {
        PyErr_Format(PyExc_AttributeError, "type object '%s' has no attribute '%U'", c->name ? c->name : "CanopyClass", name);
        return NULL;
    }
    return pyb_rt_to_py(out, 0);
}

static void pyb_inst_dealloc(PyObject *self_obj)
{
    CanopyInstObject *self = (CanopyInstObject *)self_obj;
    Py_XDECREF(self->dict);
    self->dict = NULL;
    pyb_cb_root_free(self->root);
    self->root = NULL;
    Py_TYPE(self_obj)->tp_free(self_obj);
}

static PyObject *pyb_inst_call(PyObject *self_obj, PyObject *args, PyObject *kwargs)
{
    CanopyInstObject *self = (CanopyInstObject *)self_obj;
    if (self->root) return pyb_call_rt_val(self->root->fn, args, kwargs);
    PyErr_Format(PyExc_TypeError, "'%s' object is not callable", Py_TYPE(self_obj)->tp_name);
    return NULL;
}

static PyObject *pyb_inst_getattro(PyObject *self_obj, PyObject *name)
{
    PyObject *res = PyObject_GenericGetAttr(self_obj, name);
    if (res || !PyErr_ExceptionMatches(PyExc_AttributeError)) return res;
    CanopyInstObject *self = (CanopyInstObject *)self_obj;
    if (!self->root) return NULL;
    Py_ssize_t klen = 0;
    const char *ks = PyUnicode_AsUTF8AndSize(name, &klen);
    if (!ks) return NULL;
    PyErr_Clear();
    rt_str kcopy = pyb_copy_str(ks, (int64_t)klen);
    const rt_name *nm = rt_name_intern(kcopy);
    rt_val miss = rt_val_dummy();
    rt_val out = miss;
    int had_exc = 0;
    rt_val caught = rt_val_none();
    pyb_alias_ctx *saved_alias = pyb_cur_alias;
    pyb_cur_alias = NULL;
    PyThreadState *saved = PyEval_SaveThread();
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        out = rt_val_getattr_default(self->root->fn, nm, miss);
        rt_try_pop(&t);
    } else {
        caught = rt_try_caught(&t);
        had_exc = 1;
    }
    PyEval_RestoreThread(saved);
    pyb_cur_alias = saved_alias;
    if (had_exc) {
        const char *ename = rt_val_is_obj(caught) && rt_val_obj_ptr(caught)->cls ? rt_val_obj_ptr(caught)->cls->name : "RuntimeError";
        rt_str emsg = rt_val_to_str(caught);
        PyObject *pe = pyb_exc_class_for_name(ename);
        PyObject *ps = PyUnicode_FromStringAndSize(emsg.p ? emsg.p : "", (Py_ssize_t)emsg.len);
        if (ps) { PyErr_SetObject(pe, ps); Py_DECREF(ps); } else { PyErr_SetString(pe, ""); }
        return NULL;
    }
    if (rt_val_is_dummy(out)) {
        PyErr_Format(PyExc_AttributeError, "'%s' object has no attribute '%U'", Py_TYPE(self_obj)->tp_name, name);
        return NULL;
    }
    return pyb_rt_to_py(out, 0);
}

static PyObject *pyb_inst_repr(PyObject *self_obj)
{
    CanopyInstObject *self = (CanopyInstObject *)self_obj;
    if (!self->root) return PyBaseObject_Type.tp_repr(self_obj);
    pyb_alias_ctx *saved_alias = pyb_cur_alias;
    pyb_cur_alias = NULL;
    PyThreadState *saved = PyEval_SaveThread();
    rt_str rs = rt_val_repr(self->root->fn);
    PyEval_RestoreThread(saved);
    pyb_cur_alias = saved_alias;
    return PyUnicode_FromStringAndSize(rs.p ? rs.p : "", (Py_ssize_t)rs.len);
}

static PyTypeObject CanopyMetaType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "canopy.ClassMetaProxy",
    .tp_call = pyb_meta_call,
    .tp_getattro = pyb_meta_getattro,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
};

static PyGetSetDef pyb_inst_getset[2] = {
    { "__dict__", NULL, NULL, NULL, NULL },
    { NULL, NULL, NULL, NULL, NULL },
};

static PyTypeObject CanopyInstType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "canopy.ObjectProxy",
    .tp_basicsize = sizeof(CanopyInstObject),
    .tp_dealloc = pyb_inst_dealloc,
    .tp_repr = pyb_inst_repr,
    .tp_call = pyb_inst_call,
    .tp_getattro = pyb_inst_getattro,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
    .tp_dictoffset = (Py_ssize_t)offsetof(CanopyInstObject, dict),
};

static PyObject *pyb_make_class_proxy(rt_class *c, int depth)
{
    PyObject *existing = pyb_cls_cache_find_rt(c);
    if (existing) {
        Py_INCREF(existing);
        return existing;
    }
    PyObject *base = NULL;
    if (depth < 16 && c->nbases > 0 && c->bases && c->bases[0] && !rt_class_is_builtin(c->bases[0]) && c->bases[0] != c) {
        base = pyb_make_class_proxy(c->bases[0], depth + 1);
        if (!base) return NULL;
    } else {
        base = (PyObject *)&CanopyInstType;
        Py_INCREF(base);
    }
    PyObject *py_name = PyUnicode_FromString(c->name ? c->name : "CanopyClass");
    PyObject *bases = PyTuple_Pack(1, base);
    Py_DECREF(base);
    PyObject *ns = PyDict_New();
    if (!py_name || !bases || !ns) {
        Py_XDECREF(py_name);
        Py_XDECREF(bases);
        Py_XDECREF(ns);
        return NULL;
    }
    if (c->qual) {
        PyObject *pq = PyUnicode_FromString(c->qual);
        if (pq) { PyDict_SetItemString(ns, "__qualname__", pq); Py_DECREF(pq); }
    }
    PyObject *args3 = PyTuple_Pack(3, py_name, bases, ns);
    Py_DECREF(py_name);
    Py_DECREF(bases);
    Py_DECREF(ns);
    if (!args3) return NULL;
    PyObject *py_cls = PyType_Type.tp_call((PyObject *)&CanopyMetaType, args3, NULL);
    Py_DECREF(args3);
    if (!py_cls) return NULL;
    if (pyb_cls_cache_len >= pyb_cls_cache_cap) {
        size_t ncap = pyb_cls_cache_cap ? pyb_cls_cache_cap * 2 : 32;
        pyb_cls_cache_ent *nc = (pyb_cls_cache_ent *)realloc(pyb_cls_cache, ncap * sizeof *nc);
        if (!nc) { Py_DECREF(py_cls); return PyErr_NoMemory(); }
        pyb_cls_cache = nc;
        pyb_cls_cache_cap = ncap;
    }
    pyb_cls_cache[pyb_cls_cache_len].cls = c;
    pyb_cls_cache[pyb_cls_cache_len].py_type = py_cls;
    pyb_cls_cache_len++;
    Py_INCREF(py_cls);
    return py_cls;
}

static PyObject *pyb_make_inst_proxy(rt_val v, int depth)
{
    rt_obj *o = rt_val_obj_ptr(v);
    PyObject *aliased = pyb_alias_find_rt(o);
    if (aliased) return aliased;
    PyObject *py_type = pyb_make_class_proxy(o->cls, 0);
    if (!py_type) return NULL;
    CanopyInstObject *inst = (CanopyInstObject *)PyType_GenericAlloc((PyTypeObject *)py_type, 0);
    Py_DECREF(py_type);
    if (!inst) return NULL;
    inst->root = pyb_cb_root_new(v);
    if (!inst->root) { Py_DECREF(inst); return PyErr_NoMemory(); }
    pyb_alias_record(o, (PyObject *)inst, v);
    inst->dict = PyDict_New();
    if (!inst->dict) { Py_DECREF(inst); return NULL; }
    pyb_alias_ctx *saved_alias = pyb_cur_alias;
    pyb_cur_alias = NULL;
    PyThreadState *saved = PyEval_SaveThread();
    rt_val dv = rt_val_getattr_default(v, rt_wk(RT_WK_DICT), rt_val_none());
    rt_val pfs = rt_val_dummy(), pex = rt_val_dummy(), ppr = rt_val_dummy();
    (void)rt_obj_extra_get(o, rt_name_c("__pydantic_fields_set__"), &pfs);
    (void)rt_obj_extra_get(o, rt_name_c("__pydantic_extra__"), &pex);
    (void)rt_obj_extra_get(o, rt_name_c("__pydantic_private__"), &ppr);
    PyEval_RestoreThread(saved);
    pyb_cur_alias = saved_alias;
    if (rt_val_is_dict(dv)) {
        rt_dict *d = rt_val_dict_ptr(dv);
        for (int64_t i = 0; i < d->nent; i++) {
            if (rt_val_is_dummy(d->ent[i].key) || !rt_val_is_str(d->ent[i].key)) continue;
            const rt_str *ks = rt_val_str_ptr(d->ent[i].key);
            PyObject *pk = PyUnicode_FromStringAndSize(ks->p ? ks->p : "", (Py_ssize_t)ks->len);
            if (!pk) { Py_DECREF(inst); return NULL; }
            PyObject *pv = pyb_rt_to_py(d->ent[i].value, depth + 1);
            if (!pv) { Py_DECREF(pk); Py_DECREF(inst); return NULL; }
            int rc = PyDict_SetItem(inst->dict, pk, pv);
            Py_DECREF(pk);
            Py_DECREF(pv);
            if (rc < 0) { Py_DECREF(inst); return NULL; }
        }
    }
    static const char *const pslots[3] = { "__pydantic_fields_set__", "__pydantic_extra__", "__pydantic_private__" };
    rt_val pvals[3] = { pfs, pex, ppr };
    for (int i = 0; i < 3; i++) {
        if (rt_val_is_dummy(pvals[i])) continue;
        PyObject *pv = pyb_rt_to_py(pvals[i], depth + 1);
        if (!pv) { Py_DECREF(inst); return NULL; }
        int rc = PyDict_SetItemString(inst->dict, pslots[i], pv);
        Py_DECREF(pv);
        if (rc < 0) { Py_DECREF(inst); return NULL; }
    }
    return (PyObject *)inst;
}

static rt_val pyb_exc_getattr_fn(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_val_is_str(a[1])) rt_fail("TypeError", "__getattr__() expects (self, name)");
    rt_val orig = rt_val_none();
    if (rt_val_is_obj(a[0]) && rt_obj_extra_get(rt_val_obj_ptr(a[0]), rt_name_c("__canopy_pyexc__"), &orig) && rt_val_is_pyobj(orig)) {
        const rt_str *ns = rt_val_str_ptr(a[1]);
        const rt_name *nm = rt_name_intern(*ns);
        return rt_val_getattr(orig, nm);
    }
    const rt_str *ns = rt_val_str_ptr(a[1]);
    const char *cname = rt_val_is_obj(a[0]) && rt_val_obj_ptr(a[0])->cls ? rt_val_obj_ptr(a[0])->cls->name : "Exception";
    rt_fail_fmt("AttributeError", "'%s' object has no attribute '%.*s'", cname, (int)ns->len, ns->p ? ns->p : "");
}
static rt_func pyb_fn_exc_getattr = { .fn = pyb_exc_getattr_fn, .name = "__getattr__", .nparams = 2 };

/* ---------- exception bridging (CPython PyErr -> Canopy rt_raise_val) ---------- */

static rt_class *pyb_custom_exc_class(PyTypeObject *tp, const char *short_nm, rt_class *base_cls)
{
    PYB_LOCK(pyb_list_mu);
    for (pyb_exc_cls_entry *e = pyb_exc_cls_head; e; e = e->next) {
        if (e->py_type == tp) {
            PYB_UNLOCK(pyb_list_mu);
            return &e->cls;
        }
    }
    pyb_exc_cls_entry *e = (pyb_exc_cls_entry *)calloc(1, sizeof *e);
    if (!e) {
        PYB_UNLOCK(pyb_list_mu);
        return base_cls;
    }
    size_t nlen = strlen(short_nm);
    e->name_copy = (char *)malloc(nlen + 1u);
    if (!e->name_copy) {
        free(e);
        PYB_UNLOCK(pyb_list_mu);
        return base_cls;
    }
    memcpy(e->name_copy, short_nm, nlen + 1u);
    e->py_type = tp;
    e->bases[0] = base_cls;
    e->slots[0] = (rt_slot)RT_SLOT_FN("__getattr__", pyb_fn_exc_getattr);
    e->cls.name = e->name_copy;
    e->cls.size = sizeof(struct rt_exc);
    e->cls.slots = e->slots;
    e->cls.nslots = 1;
    e->cls.ready = RT_CLS_BUILTIN | RT_CLS_HAS_GETATTR;
    e->cls.bases = e->bases;
    e->cls.nbases = 1;
    e->cls.is_exc = 1;
    e->next = pyb_exc_cls_head;
    pyb_exc_cls_head = e;
    PYB_UNLOCK(pyb_list_mu);
    return &e->cls;
}

static rt_class *pyb_map_exc_class(PyObject *ptype)
{
    static const struct { const char *name; rt_class *cls; } tab[] = {
        { "ModuleNotFoundError", &rt_exc_ModuleNotFoundError },
        { "ImportError", &rt_exc_ImportError },
        { "ValueError", &rt_exc_ValueError },
        { "TypeError", &rt_exc_TypeError },
        { "IndexError", &rt_exc_IndexError },
        { "KeyError", &rt_exc_KeyError },
        { "AttributeError", &rt_exc_AttributeError },
        { "ZeroDivisionError", &rt_exc_ZeroDivisionError },
        { "OverflowError", &rt_exc_OverflowError },
        { "FloatingPointError", &rt_exc_FloatingPointError },
        { "ArithmeticError", &rt_exc_ArithmeticError },
        { "NotImplementedError", &rt_exc_NotImplementedError },
        { "RecursionError", &rt_exc_RecursionError },
        { "RuntimeError", &rt_exc_RuntimeError },
        { "UnboundLocalError", &rt_exc_UnboundLocalError },
        { "NameError", &rt_exc_NameError },
        { "FileNotFoundError", &rt_exc_FileNotFoundError },
        { "FileExistsError", &rt_exc_FileExistsError },
        { "PermissionError", &rt_exc_PermissionError },
        { "IsADirectoryError", &rt_exc_IsADirectoryError },
        { "NotADirectoryError", &rt_exc_NotADirectoryError },
        { "TimeoutError", &rt_exc_TimeoutError },
        { "OSError", &rt_exc_OSError },
        { "LookupError", &rt_exc_LookupError },
        { "AssertionError", &rt_exc_AssertionError },
        { "MemoryError", &rt_exc_MemoryError },
        { "EOFError", &rt_exc_EOFError },
        { "StopAsyncIteration", &rt_exc_StopAsyncIteration },
        { "StopIteration", &rt_exc_StopIteration },
        { "BufferError", &rt_exc_BufferError },
        { "SystemError", &rt_exc_SystemError },
        { "UnicodeDecodeError", &rt_exc_UnicodeDecodeError },
        { "UnicodeEncodeError", &rt_exc_UnicodeEncodeError },
        { "UnicodeError", &rt_exc_UnicodeError },
        { "IndentationError", &rt_exc_IndentationError },
        { "SyntaxError", &rt_exc_SyntaxError },
        { "SystemExit", &rt_exc_SystemExit },
        { "KeyboardInterrupt", &rt_exc_KeyboardInterrupt },
        { "Exception", &rt_exc_Exception },
        { "BaseException", &rt_exc_BaseException },
    };
    rt_class *base_cls = &rt_exc_RuntimeError;
    if (ptype && PyType_Check(ptype)) {
        PyObject *mro = ((PyTypeObject *)ptype)->tp_mro;
        if (mro && PyTuple_Check(mro)) {
            Py_ssize_t n = PyTuple_GET_SIZE(mro);
            for (Py_ssize_t i = 0; i < n; i++) {
                PyObject *base = PyTuple_GET_ITEM(mro, i);
                if (!PyType_Check(base)) continue;
                const char *nm = ((PyTypeObject *)base)->tp_name;
                const char *dot = nm ? strrchr(nm, '.') : NULL;
                const char *short_nm = dot ? dot + 1 : nm;
                if (!short_nm) continue;
                for (size_t k = 0; k < sizeof tab / sizeof tab[0]; k++) {
                    if (strcmp(short_nm, tab[k].name) == 0) {
                        base_cls = tab[k].cls;
                        goto found_base;
                    }
                }
            }
        }
    found_base:;
        const char *own_nm = ((PyTypeObject *)ptype)->tp_name;
        const char *own_dot = own_nm ? strrchr(own_nm, '.') : NULL;
        const char *own_short = own_dot ? own_dot + 1 : own_nm;
        if (own_short && own_short[0] && strcmp(own_short, base_cls->name) != 0) {
            return pyb_custom_exc_class((PyTypeObject *)ptype, own_short, base_cls);
        }
    }
    return base_cls;
}

static _Noreturn void pyb_raise_from_pyerr(PyGILState_STATE gstate)
{
    PyObject *ptype = NULL, *pvalue = NULL, *ptb = NULL;
    PyErr_Fetch(&ptype, &pvalue, &ptb);
    PyErr_NormalizeException(&ptype, &pvalue, &ptb);

    rt_class *cls = pyb_map_exc_class(ptype);
    rt_val py_exc_val = pvalue ? pyb_wrap_borrow(pvalue) : rt_val_none();
    rt_val arg_val = rt_val_none();
    int has_arg = 0;

    if (pvalue) {
        /* KeyError takes the raw key as args[0] so Canopy's KeyError.__str__ formats it identically. */
        if (cls == &rt_exc_KeyError) {
            PyObject *eargs = PyObject_GetAttrString(pvalue, "args");
            if (eargs && PyTuple_Check(eargs) && PyTuple_GET_SIZE(eargs) == 1) {
                arg_val = pyb_py_to_rt(PyTuple_GET_ITEM(eargs, 0), 0);
                has_arg = 1;
            }
            Py_XDECREF(eargs);
            PyErr_Clear();
        }
        if (!has_arg) {
            PyObject *s = PyObject_Str(pvalue);
            if (s) {
                rt_str msg = pyb_py_to_rt_str(s);
                if (msg.len > 0) {
                    arg_val = rt_val_str(msg);
                    has_arg = 1;
                }
                Py_DECREF(s);
            } else {
                PyErr_Clear();
            }
        }
    }
    Py_XDECREF(ptype);
    Py_XDECREF(pvalue);
    Py_XDECREF(ptb);

    /* MUST release the GIL before longjmp via rt_raise_val! */
    PyGILState_Release(gstate);

    rt_val exc = has_arg ? rt_exc_make(cls, 1, &arg_val) : rt_exc_make(cls, 0, NULL);
    if (!rt_val_is_none(py_exc_val)) {
        rt_raw_setattr(exc, rt_name_c("__canopy_pyexc__"), py_exc_val);
    }
    rt_raise_val(exc);
}

/* ---------- lazy initialization ---------- */

static void pyb_ensure_init(void)
{
    if (pyb_inited) return;
    PYB_LOCK(pyb_init_mu);
    if (!pyb_inited) {
        rt_pybridge_ops = &pyb_ops_table;
        if (!pyb_hooks_registered) {
            pyb_hooks_registered = 1;
            rt_gc_add_sweep_hook(pyb_gc_sweep);
            rt_gc_add_root_hook(pyb_gc_mark_roots);
        }
        int already = Py_IsInitialized();
        if (!already) {
#if PY_VERSION_HEX >= 0x03080000
            if (pyb_cfg_exe && pyb_cfg_exe[0]) {
                PyConfig cfg;
                PyConfig_InitPythonConfig(&cfg);
                cfg.install_signal_handlers = 0;
                cfg.parse_argv = 0;
                PyStatus st = PyConfig_SetBytesString(&cfg, &cfg.executable, pyb_cfg_exe);
                if (!PyStatus_Exception(st)) {
                    st = Py_InitializeFromConfig(&cfg);
                }
                PyConfig_Clear(&cfg);
                if (PyStatus_Exception(st)) {
                    Py_InitializeEx(0);
                }
            } else if (pyb_cfg_home && pyb_cfg_home[0]) {
                PyConfig cfg;
                PyConfig_InitPythonConfig(&cfg);
                cfg.install_signal_handlers = 0;
                cfg.parse_argv = 0;
                PyStatus st = PyConfig_SetBytesString(&cfg, &cfg.home, pyb_cfg_home);
                if (!PyStatus_Exception(st)) {
                    st = Py_InitializeFromConfig(&cfg);
                }
                PyConfig_Clear(&cfg);
                if (PyStatus_Exception(st)) {
                    Py_InitializeEx(0);
                }
            } else {
                Py_InitializeEx(0);
            }
#else
            Py_InitializeEx(0);
#endif
        }
        PyGILState_STATE gstate = already ? PyGILState_Ensure() : PyGILState_LOCKED;
        if (PyType_Ready(&CanopyCallableType) < 0) {
            PyErr_Clear();
        }
        CanopyMetaType.tp_base = &PyType_Type;
        if (PyType_Ready(&CanopyMetaType) < 0) {
            PyErr_Clear();
        }
        pyb_inst_getset[0].get = PyObject_GenericGetDict;
        pyb_inst_getset[0].set = PyObject_GenericSetDict;
        CanopyInstType.tp_getset = pyb_inst_getset;
        CanopyInstType.tp_new = PyType_GenericNew;
        if (PyType_Ready(&CanopyInstType) < 0) {
            PyErr_Clear();
        }
        /* Append any discovered search paths / site-packages not already on sys.path. */
        if (pyb_cfg_paths && pyb_cfg_npaths > 0) {
            PyObject *sys_path = PySys_GetObject("path");
            if (sys_path && PyList_Check(sys_path)) {
                for (int64_t i = 0; i < pyb_cfg_npaths; i++) {
                    if (!pyb_cfg_paths[i] || !pyb_cfg_paths[i][0]) continue;
                    PyObject *p = PyUnicode_DecodeFSDefault(pyb_cfg_paths[i]);
                    if (!p) { PyErr_Clear(); continue; }
                    int has = PySequence_Contains(sys_path, p);
                    if (has == 0) {
                        PyList_Append(sys_path, p);
                    } else if (has < 0) {
                        PyErr_Clear();
                    }
                    Py_DECREF(p);
                }
            }
        }
        if (already) {
            PyGILState_Release(gstate);
        } else {
            /* Release the GIL so any Canopy OS thread can acquire it via PyGILState_Ensure(). */
            pyb_main_tstate = PyEval_SaveThread();
        }
        pyb_inited = 1;
    }
    PYB_UNLOCK(pyb_init_mu);
}

void rt_pybridge_configure(const char *py_exe, const char *py_home, const char *const *paths, int64_t npaths)
{
    rt_pybridge_ops = &pyb_ops_table;
    pyb_cfg_exe = py_exe;
    pyb_cfg_home = py_home;
    pyb_cfg_paths = paths;
    pyb_cfg_npaths = npaths;
}

/* ---------- bidirectional marshaling ---------- */

static PyObject *pyb_builtin_class_to_py(rt_class *c)
{
    if (c == &rt_type_int) return (PyObject *)&PyLong_Type;
    if (c == &rt_type_float) return (PyObject *)&PyFloat_Type;
    if (c == &rt_type_bool) return (PyObject *)&PyBool_Type;
    if (c == &rt_type_str) return (PyObject *)&PyUnicode_Type;
    if (c == &rt_type_bytes) return (PyObject *)&PyBytes_Type;
    if (c == &rt_type_bytearray) return (PyObject *)&PyByteArray_Type;
    if (c == &rt_type_memoryview) return (PyObject *)&PyMemoryView_Type;
    if (c == &rt_type_complex) return (PyObject *)&PyComplex_Type;
    if (c == &rt_type_list) return (PyObject *)&PyList_Type;
    if (c == &rt_type_tuple) return (PyObject *)&PyTuple_Type;
    if (c == &rt_type_dict) return (PyObject *)&PyDict_Type;
    if (c == &rt_type_set) return (PyObject *)&PySet_Type;
    if (c == &rt_type_frozenset) return (PyObject *)&PyFrozenSet_Type;
    if (c == &rt_type_object) return (PyObject *)&PyBaseObject_Type;
    if (c == &rt_type_slice) return (PyObject *)&PySlice_Type;
    if (c == &rt_type_type) return (PyObject *)&PyType_Type;
    if (c == &rt_type_range) return (PyObject *)&PyRange_Type;
    if (c == &rt_type_NoneType) return (PyObject *)Py_TYPE(Py_None);
    if (c->is_exc && rt_class_is_builtin(c)) return pyb_exc_class_for_name(c->name);
    return NULL;
}

static PyObject *pyb_rt_to_py(rt_val v, int depth)
{
    if (depth > 64) {
        PyErr_SetString(PyExc_RecursionError, "maximum recursion depth exceeded during pybridge conversion");
        return NULL;
    }
    switch (rt_val_tag(v)) {
    case RT_T_NONE:
        Py_INCREF(Py_None);
        return Py_None;
    case RT_T_BOOL:
        if (rt_val_bval(v)) { Py_INCREF(Py_True); return Py_True; }
        Py_INCREF(Py_False);
        return Py_False;
    case RT_T_INT:
        return PyLong_FromLongLong((long long)rt_val_i48(v));
    case RT_T_BIG: {
        rt_int i64;
        if (rt_big_to_i64(v, &i64)) return PyLong_FromLongLong((long long)i64);
        rt_str hex = rt_big_to_pow2(v, 4, false);
        int neg = rt_val_big_ptr(v)->neg;
        char *buf = (char *)malloc((size_t)hex.len + 2u);
        if (!buf) return PyErr_NoMemory();
        size_t off = 0;
        if (neg) buf[off++] = '-';
        memcpy(buf + off, hex.p, (size_t)hex.len);
        buf[off + (size_t)hex.len] = '\0';
        PyObject *r = PyLong_FromString(buf, NULL, 16);
        free(buf);
        return r;
    }
    case RT_T_FLOAT:
        return PyFloat_FromDouble(rt_val_flt(v));
    case RT_T_COMPLEX: {
        const rt_complex *cx = rt_val_complex_ptr(v);
        return PyComplex_FromDoubles(cx->re, cx->im);
    }
    case RT_T_STR: {
        const rt_str *s = rt_val_str_ptr(v);
        return PyUnicode_FromStringAndSize(s->p, (Py_ssize_t)s->len);
    }
    case RT_T_BYTES: {
        const rt_bytes *b = rt_val_bytes_ptr(v);
        return PyBytes_FromStringAndSize((const char *)b->p, (Py_ssize_t)b->len);
    }
    case RT_T_BYTEARRAY: {
        const rt_bytes *b = rt_val_bytes_ptr(v);
        return PyByteArray_FromStringAndSize((const char *)b->p, (Py_ssize_t)b->len);
    }
    case RT_T_MEMVIEW: {
        const rt_bytes *b = rt_val_bytes_ptr(v);
        PyObject *by = PyBytes_FromStringAndSize((const char *)b->p, (Py_ssize_t)b->len);
        if (!by) return NULL;
        PyObject *mv = PyMemoryView_FromObject(by);
        Py_DECREF(by);
        return mv;
    }
    case RT_T_LIST: {
        rt_list *l = rt_val_list_ptr(v);
        PyObject *aliased = pyb_alias_find_rt(l);
        if (aliased) return aliased;
        PyObject *pl = PyList_New((Py_ssize_t)l->len);
        if (!pl) return NULL;
        pyb_alias_record(l, pl, v);
        if (l->kind == RT_LIST_INT) {
            for (int64_t i = 0; i < l->len; i++) {
                PyObject *it = PyLong_FromLongLong((long long)l->u.i[i]);
                if (!it) { Py_DECREF(pl); return NULL; }
                PyList_SET_ITEM(pl, (Py_ssize_t)i, it);
            }
        } else if (l->kind == RT_LIST_VAL) {
            for (int64_t i = 0; i < l->len; i++) {
                PyObject *it = pyb_rt_to_py(l->u.v[i], depth + 1);
                if (!it) { Py_DECREF(pl); return NULL; }
                PyList_SET_ITEM(pl, (Py_ssize_t)i, it);
            }
        }
        return pl;
    }
    case RT_T_TUPLE: {
        rt_tuple *t = rt_val_tuple_ptr(v);
        PyObject *pt = PyTuple_New((Py_ssize_t)t->len);
        if (!pt) return NULL;
        for (int64_t i = 0; i < t->len; i++) {
            PyObject *it = pyb_rt_to_py(t->items[i], depth + 1);
            if (!it) { Py_DECREF(pt); return NULL; }
            PyTuple_SET_ITEM(pt, (Py_ssize_t)i, it);
        }
        return pt;
    }
    case RT_T_DICT: {
        rt_dict *d = rt_val_dict_ptr(v);
        PyObject *aliased = pyb_alias_find_rt(d);
        if (aliased) return aliased;
        PyObject *pd = PyDict_New();
        if (!pd) return NULL;
        pyb_alias_record(d, pd, v);
        for (int64_t i = 0; i < d->nent; i++) {
            if (rt_val_is_dummy(d->ent[i].key)) continue;
            PyObject *pk = pyb_rt_to_py(d->ent[i].key, depth + 1);
            if (!pk) { Py_DECREF(pd); return NULL; }
            PyObject *pv = pyb_rt_to_py(d->ent[i].value, depth + 1);
            if (!pv) { Py_DECREF(pk); Py_DECREF(pd); return NULL; }
            int rc = PyDict_SetItem(pd, pk, pv);
            Py_DECREF(pk);
            Py_DECREF(pv);
            if (rc < 0) { Py_DECREF(pd); return NULL; }
        }
        return pd;
    }
    case RT_T_SET: {
        rt_set *s = rt_val_set_ptr(v);
        PyObject *ps = s->frozen ? PyFrozenSet_New(NULL) : PySet_New(NULL);
        if (!ps) return NULL;
        int64_t cap = s->table ? (s->mask + 1) : 0;
        for (int64_t i = 0; i < cap; i++) {
            rt_val k = s->table[i].key;
            if (rt_val_is_set_null(k) || rt_val_is_dummy(k)) continue;
            PyObject *pk = pyb_rt_to_py(k, depth + 1);
            if (!pk) { Py_DECREF(ps); return NULL; }
            int rc = PySet_Add(ps, pk);
            Py_DECREF(pk);
            if (rc < 0) { Py_DECREF(ps); return NULL; }
        }
        return ps;
    }
    case RT_T_RANGE: {
        const rt_range *r = rt_val_range_ptr(v);
        PyObject *a, *b, *c;
        if (r->big) {
            a = pyb_rt_to_py(r->big[0], depth + 1);
            b = pyb_rt_to_py(r->big[1], depth + 1);
            c = pyb_rt_to_py(r->big[2], depth + 1);
        } else {
            a = PyLong_FromLongLong((long long)r->start);
            b = PyLong_FromLongLong((long long)r->stop);
            c = PyLong_FromLongLong((long long)r->step);
        }
        if (!a || !b || !c) { Py_XDECREF(a); Py_XDECREF(b); Py_XDECREF(c); return NULL; }
        PyObject *res = PyObject_CallFunctionObjArgs((PyObject *)&PyRange_Type, a, b, c, NULL);
        Py_DECREF(a); Py_DECREF(b); Py_DECREF(c);
        return res;
    }
    case RT_T_PYOBJ: {
        PyObject *obj = rt_val_pyobj_ptr(v)->py;
        if (!obj) { Py_INCREF(Py_None); return Py_None; }
        Py_INCREF(obj);
        return obj;
    }
    case RT_T_OBJ: {
        if (rt_is_ellipsis(v)) { Py_INCREF(Py_Ellipsis); return Py_Ellipsis; }
        if (rt_is_not_impl_obj(v)) { Py_INCREF(Py_NotImplemented); return Py_NotImplemented; }
        rt_val sa, sb, sc;
        if (rt_slice_unpack(v, &sa, &sb, &sc)) {
            PyObject *pa = pyb_rt_to_py(sa, depth + 1);
            PyObject *pb = pa ? pyb_rt_to_py(sb, depth + 1) : NULL;
            PyObject *pc = pb ? pyb_rt_to_py(sc, depth + 1) : NULL;
            if (!pa || !pb || !pc) { Py_XDECREF(pa); Py_XDECREF(pb); Py_XDECREF(pc); return NULL; }
            PyObject *sl = PySlice_New(pa, pb, pc);
            Py_DECREF(pa); Py_DECREF(pb); Py_DECREF(pc);
            return sl;
        }
        rt_val orig = rt_val_getattr_default(v, rt_name_c("__canopy_pyexc__"), rt_val_none());
        if (rt_val_is_pyobj(orig) && rt_val_pyobj_ptr(orig)->py) {
            PyObject *pe = rt_val_pyobj_ptr(orig)->py;
            Py_INCREF(pe);
            return pe;
        }
        if (rt_val_obj_ptr(v)->cls && !rt_class_is_builtin(rt_val_obj_ptr(v)->cls)) {
            return pyb_make_inst_proxy(v, depth);
        }
        return pyb_make_callback_proxy(v);
    }
    case RT_T_CLASS: {
        PyObject *bt = pyb_builtin_class_to_py(rt_val_class_ptr(v));
        if (bt) { Py_INCREF(bt); return bt; }
        return pyb_make_class_proxy(rt_val_class_ptr(v), 0);
    }
    case RT_T_FUNC:
    case RT_T_BOUND:
        return pyb_make_callback_proxy(v);
    default:
        return pyb_make_callback_proxy(v);
    }
}

static rt_val pyb_pylong_to_rt(PyObject *obj)
{
    int overflow = 0;
    long long v = PyLong_AsLongLongAndOverflow(obj, &overflow);
    if (!overflow && !PyErr_Occurred()) {
        return rt_val_int((rt_int)v);
    }
    PyErr_Clear();
    PyObject *hex_s = PyNumber_ToBase(obj, 16);
    if (!hex_s) {
        PyErr_Clear();
        return pyb_wrap_borrow(obj);
    }
    Py_ssize_t len = 0;
    const char *s = PyUnicode_AsUTF8AndSize(hex_s, &len);
    if (!s) {
        Py_DECREF(hex_s);
        PyErr_Clear();
        return pyb_wrap_borrow(obj);
    }
    int neg = 0;
    Py_ssize_t i = 0;
    if (i < len && s[i] == '-') { neg = 1; i++; }
    if (i + 1 < len && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) i += 2;
    Py_ssize_t ndigs = len - i;
    unsigned char *digs = (unsigned char *)malloc((size_t)(ndigs > 0 ? ndigs : 1));
    if (!digs) {
        Py_DECREF(hex_s);
        return pyb_wrap_borrow(obj);
    }
    for (Py_ssize_t k = 0; k < ndigs; k++) {
        char c = s[i + k];
        if (c >= '0' && c <= '9') digs[k] = (unsigned char)(c - '0');
        else if (c >= 'a' && c <= 'f') digs[k] = (unsigned char)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') digs[k] = (unsigned char)(c - 'A' + 10);
        else digs[k] = 0;
    }
    rt_val res = rt_big_from_digits(digs, (int64_t)ndigs, 16, neg);
    free(digs);
    Py_DECREF(hex_s);
    return res;
}

/* Borrows `obj` (caller owns its reference). Uses *_CheckExact so NumPy scalars
 * (np.float64, np.int64, np.bool_) stay opaque RT_T_PYOBJ handles with exact CPython repr/methods. */
static rt_val pyb_py_to_rt(PyObject *obj, int depth)
{
    if (!obj || obj == Py_None) return rt_val_none();
    if (obj == Py_True) return rt_val_bool(true);
    if (obj == Py_False) return rt_val_bool(false);
    if (obj == Py_Ellipsis) return rt_ellipsis();
    if (obj == Py_NotImplemented) return rt_not_implemented();
    if (Py_TYPE(obj) == &CanopyCallableType) {
        CanopyCallableObject *cb = (CanopyCallableObject *)obj;
        return cb->root ? cb->root->fn : rt_val_none();
    }
    if (PyType_Check(obj)) {
        rt_class *c = pyb_cls_cache_find_py(obj);
        if (c) return rt_val_class(c);
    }
    if (PyObject_TypeCheck(obj, &CanopyInstType)) {
        CanopyInstObject *inst = (CanopyInstObject *)obj;
        if (inst->root) {
            if (rt_val_is_obj(inst->root->fn)) pyb_sync_inst_to_rt(inst, rt_val_obj_ptr(inst->root->fn), depth);
            return inst->root->fn;
        }
        rt_class *c = pyb_cls_cache_find_py((PyObject *)Py_TYPE(obj));
        if (c) {
            (void)rt_class_is_subclass(c, &rt_type_object);
            rt_obj *ro = rt_obj_new(c, c->size ? c->size : sizeof(rt_obj));
            rt_val rv = rt_val_obj(ro);
            inst->root = pyb_cb_root_new(rv);
            pyb_sync_inst_to_rt(inst, ro, depth);
            return rv;
        }
    }
    if (PyLong_CheckExact(obj)) return pyb_pylong_to_rt(obj);
    if (PyFloat_CheckExact(obj)) return rt_val_float(PyFloat_AS_DOUBLE(obj));
    if (PyComplex_CheckExact(obj)) return rt_val_complex(PyComplex_RealAsDouble(obj), PyComplex_ImagAsDouble(obj));
    if (PyUnicode_CheckExact(obj)) {
        Py_ssize_t len = 0;
        const char *s = PyUnicode_AsUTF8AndSize(obj, &len);
        if (s) return rt_val_str(pyb_copy_str(s, (int64_t)len));
        PyErr_Clear();
    }
    if (PyBytes_CheckExact(obj)) {
        return rt_bytes_from(PyBytes_AS_STRING(obj), (int64_t)PyBytes_GET_SIZE(obj));
    }
    if (PyByteArray_CheckExact(obj)) {
        return rt_bytearray_from(PyByteArray_AS_STRING(obj), (int64_t)PyByteArray_GET_SIZE(obj));
    }
    if (depth < 32) {
        if (PyTuple_CheckExact(obj)) {
            Py_ssize_t n = PyTuple_GET_SIZE(obj);
            rt_tuple *t = rt_tuple_new((int64_t)n);
            for (Py_ssize_t i = 0; i < n; i++) {
                rt_val item = pyb_py_to_rt(PyTuple_GET_ITEM(obj, i), depth + 1);
                t->items[i] = item;
                rt_gc_wb_val(&t->items[i], item);
            }
            return rt_val_tuple(t);
        }
        if (PyList_CheckExact(obj)) {
            rt_val aliased;
            if (pyb_alias_find_py(obj, &aliased)) {
                return aliased;
            }
            Py_ssize_t n = PyList_GET_SIZE(obj);
            rt_list *l = rt_list_new();
            for (Py_ssize_t i = 0; i < n; i++) {
                rt_list_append(l, pyb_py_to_rt(PyList_GET_ITEM(obj, i), depth + 1));
            }
            return rt_val_list(l);
        }
        if (PyDict_CheckExact(obj)) {
            rt_val aliased;
            if (pyb_alias_find_py(obj, &aliased)) {
                return aliased;
            }
            rt_dict *d = rt_dict_new();
            PyObject *k, *v;
            Py_ssize_t pos = 0;
            while (PyDict_Next(obj, &pos, &k, &v)) {
                rt_dict_set(d, pyb_py_to_rt(k, depth + 1), pyb_py_to_rt(v, depth + 1));
            }
            return rt_val_dict(d);
        }
        if (PySet_CheckExact(obj) || PyFrozenSet_CheckExact(obj)) {
            int frozen = PyFrozenSet_CheckExact(obj) ? 1 : 0;
            rt_list *items = rt_list_new();
            PyObject *it = PyObject_GetIter(obj);
            if (it) {
                PyObject *el;
                while ((el = PyIter_Next(it)) != NULL) {
                    rt_list_append(items, pyb_py_to_rt(el, depth + 1));
                    Py_DECREF(el);
                }
                Py_DECREF(it);
                if (!PyErr_Occurred()) return rt_set_from(rt_val_list(items), frozen);
                PyErr_Clear();
            } else {
                PyErr_Clear();
            }
        }
    }
    return pyb_wrap_borrow(obj);
}

/* ---------- import entry points ---------- */

rt_val rt_pybridge_import(rt_str mod_name)
{
    pyb_ensure_init();
    char sbuf[256];
    char *cname = (size_t)mod_name.len < sizeof sbuf ? sbuf : (char *)malloc((size_t)mod_name.len + 1u);
    if (!cname) rt_fail("MemoryError", "out of memory");
    if (mod_name.len > 0) memcpy(cname, mod_name.p, (size_t)mod_name.len);
    cname[mod_name.len] = '\0';

    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *mod = PyImport_ImportModule(cname);
    if (cname != sbuf) free(cname);
    if (!mod) pyb_raise_from_pyerr(gstate);
    rt_val res = pyb_wrap_steal(mod);
    /* Also mirror top-level parent package into Canopy sys.modules if bridged */
    rt_val parent_res = rt_val_dummy();
    rt_str parent_name = { NULL, 0 };
    for (int64_t i = 0; i < mod_name.len; i++) {
        if (mod_name.p[i] == '.') {
            parent_name = (rt_str){ mod_name.p, i };
            PyObject *pmod = PyDict_GetItemString(PyImport_GetModuleDict(), "");
            (void)pmod;
            PyObject *pstr = PyUnicode_FromStringAndSize(parent_name.p, (Py_ssize_t)parent_name.len);
            if (pstr) {
                PyObject *pm = PyDict_GetItemWithError(PyImport_GetModuleDict(), pstr);
                Py_DECREF(pstr);
                if (pm) parent_res = pyb_wrap_borrow(pm);
                else if (PyErr_Occurred()) PyErr_Clear();
            }
            break;
        }
    }
    PyGILState_Release(gstate);
    rt_dict *smods = rt_sys_modules();
    rt_dict_set(smods, rt_val_str(mod_name), res);
    if (!rt_val_is_dummy(parent_res) && parent_name.len > 0 && !rt_dict_has(smods, rt_val_str(parent_name))) {
        rt_dict_set(smods, rt_val_str(parent_name), parent_res);
    }
    return res;
}

static rt_bool pyb_try_import(rt_str mod_name, rt_val *out)
{
    if (!pyb_inited || mod_name.len <= 0) return false;
    /* Only dynamically resolve modules already loaded in CPython or submodules of a bridged top-level package. */
    rt_dict *smods = rt_sys_modules();
    rt_str top = mod_name;
    for (int64_t i = 0; i < mod_name.len; i++) {
        if (mod_name.p[i] == '.') { top = (rt_str){ mod_name.p, i }; break; }
    }
    rt_val top_mod;
    bool top_is_bridged = rt_dict_lookup(smods, rt_val_str(top), &top_mod) && rt_val_is_pyobj(top_mod);
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pstr = PyUnicode_FromStringAndSize(mod_name.p, (Py_ssize_t)mod_name.len);
    if (!pstr) { PyErr_Clear(); PyGILState_Release(gstate); return false; }
    PyObject *existing = PyDict_GetItemWithError(PyImport_GetModuleDict(), pstr);
    if (PyErr_Occurred()) { PyErr_Clear(); existing = NULL; }
    PyObject *mod = NULL;
    if (existing) {
        Py_INCREF(existing);
        mod = existing;
    } else if (top_is_bridged) {
        mod = PyImport_Import(pstr);
        if (!mod) PyErr_Clear();
    }
    Py_DECREF(pstr);
    if (!mod) { PyGILState_Release(gstate); return false; }
    rt_val res = pyb_wrap_steal(mod);
    PyGILState_Release(gstate);
    rt_dict_set(smods, rt_val_str(mod_name), res);
    *out = res;
    return true;
}

rt_val rt_pybridge_from(rt_val mod, rt_str mod_name, rt_str attr_name)
{
    pyb_ensure_init();
    if (!rt_val_is_pyobj(mod) || !rt_val_pyobj_ptr(mod)->py) {
        rt_fail_fmt("ImportError", "cannot import name '%.*s' from '%.*s'",
                    (int)attr_name.len, attr_name.p, (int)mod_name.len, mod_name.p);
    }
    char abuf[256];
    char *aname = (size_t)attr_name.len < sizeof abuf ? abuf : (char *)malloc((size_t)attr_name.len + 1u);
    if (!aname) rt_fail("MemoryError", "out of memory");
    if (attr_name.len > 0) memcpy(aname, attr_name.p, (size_t)attr_name.len);
    aname[attr_name.len] = '\0';

    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pmod = rt_val_pyobj_ptr(mod)->py;
    PyObject *val = PyObject_GetAttrString(pmod, aname);
    if (!val) {
        if (PyErr_ExceptionMatches(PyExc_AttributeError)) {
            PyErr_Clear();
            size_t flen = (size_t)mod_name.len + 1u + (size_t)attr_name.len;
            char *full = (char *)malloc(flen + 1u);
            if (full) {
                memcpy(full, mod_name.p, (size_t)mod_name.len);
                full[mod_name.len] = '.';
                memcpy(full + mod_name.len + 1, attr_name.p, (size_t)attr_name.len);
                full[flen] = '\0';
                val = PyImport_ImportModule(full);
                free(full);
            }
            if (!val) {
                if (PyErr_ExceptionMatches(PyExc_ModuleNotFoundError)) {
                    PyErr_Clear();
                    if (aname != abuf) free(aname);
                    PyGILState_Release(gstate);
                    rt_fail_fmt("ImportError", "cannot import name '%.*s' from '%.*s'",
                                (int)attr_name.len, attr_name.p, (int)mod_name.len, mod_name.p);
                }
                if (aname != abuf) free(aname);
                pyb_raise_from_pyerr(gstate);
            }
        } else {
            if (aname != abuf) free(aname);
            pyb_raise_from_pyerr(gstate);
        }
    }
    if (aname != abuf) free(aname);
    rt_val res = pyb_py_to_rt(val, 0);
    Py_DECREF(val);
    PyGILState_Release(gstate);
    return res;
}

/* ---------- protocol ops table ---------- */

static const char *pyb_type_name(rt_val v)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    const char *raw = obj ? Py_TYPE(obj)->tp_name : "object";
    const char *dot = raw ? strrchr(raw, '.') : NULL;
    const char *short_nm = dot ? dot + 1 : (raw ? raw : "object");
    rt_str copied = pyb_copy_str(short_nm, (int64_t)strlen(short_nm));
    PyGILState_Release(gstate);
    return copied.p;
}

static rt_val pyb_type_obj(rt_val v)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    rt_val res = obj ? pyb_wrap_borrow((PyObject *)Py_TYPE(obj)) : rt_val_class(&rt_type_object);
    PyGILState_Release(gstate);
    return res;
}

static rt_bool pyb_is_same(rt_val a, rt_val b)
{
    return rt_val_pyobj_ptr(a)->py == rt_val_pyobj_ptr(b)->py;
}

static rt_bool pyb_truthy(rt_val v)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    int r = obj ? PyObject_IsTrue(obj) : 0;
    if (r < 0) pyb_raise_from_pyerr(gstate);
    PyGILState_Release(gstate);
    return r != 0;
}

static rt_int pyb_len(rt_val v)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    Py_ssize_t n = obj ? PyObject_Length(obj) : -1;
    if (n < 0) pyb_raise_from_pyerr(gstate);
    PyGILState_Release(gstate);
    return (rt_int)n;
}

static int64_t pyb_hash(rt_val v, const char **bad)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    Py_hash_t h = obj ? PyObject_Hash(obj) : -1;
    if (h == -1 && PyErr_Occurred()) {
        if (PyErr_ExceptionMatches(PyExc_TypeError) && bad) {
            PyErr_Clear();
            const char *raw = obj ? Py_TYPE(obj)->tp_name : "object";
            const char *dot = raw ? strrchr(raw, '.') : NULL;
            const char *sn = dot ? dot + 1 : (raw ? raw : "object");
            rt_str c = pyb_copy_str(sn, (int64_t)strlen(sn));
            PyGILState_Release(gstate);
            *bad = c.p;
            return 0;
        }
        pyb_raise_from_pyerr(gstate);
    }
    PyGILState_Release(gstate);
    return (int64_t)h;
}

static rt_str pyb_to_str(rt_val v)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *s = obj ? PyObject_Str(obj) : NULL;
    if (!s) pyb_raise_from_pyerr(gstate);
    rt_str res = pyb_py_to_rt_str(s);
    Py_DECREF(s);
    PyGILState_Release(gstate);
    return res;
}

static rt_str pyb_to_repr(rt_val v)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *s = obj ? PyObject_Repr(obj) : NULL;
    if (!s) pyb_raise_from_pyerr(gstate);
    rt_str res = pyb_py_to_rt_str(s);
    Py_DECREF(s);
    PyGILState_Release(gstate);
    return res;
}

static rt_str pyb_format(rt_val v, rt_str spec)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *pspec = PyUnicode_FromStringAndSize(spec.p, (Py_ssize_t)spec.len);
    if (!pspec) pyb_raise_from_pyerr(gstate);
    PyObject *s = PyObject_Format(obj, pspec);
    Py_DECREF(pspec);
    if (!s) pyb_raise_from_pyerr(gstate);
    rt_str res = pyb_py_to_rt_str(s);
    Py_DECREF(s);
    PyGILState_Release(gstate);
    return res;
}

static bool pyb_getattr(rt_val v, const rt_name *n, rt_val *out)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *r = obj ? PyObject_GetAttrString(obj, n->s.p) : NULL;
    if (!r) {
        if (PyErr_ExceptionMatches(PyExc_AttributeError)) {
            PyErr_Clear();
            PyGILState_Release(gstate);
            return false;
        }
        pyb_raise_from_pyerr(gstate);
    }
    if (out) *out = pyb_py_to_rt(r, 0);
    Py_DECREF(r);
    PyGILState_Release(gstate);
    return true;
}

static void pyb_setattr(rt_val v, const rt_name *n, rt_val val)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *pval = pyb_rt_to_py(val, 0);
    if (!pval) pyb_raise_from_pyerr(gstate);
    int rc = PyObject_SetAttrString(obj, n->s.p, pval);
    Py_DECREF(pval);
    if (rc < 0) pyb_raise_from_pyerr(gstate);
    PyGILState_Release(gstate);
}

static void pyb_delattr(rt_val v, const rt_name *n)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    int rc = PyObject_SetAttrString(obj, n->s.p, NULL);
    if (rc < 0) pyb_raise_from_pyerr(gstate);
    PyGILState_Release(gstate);
}

static rt_val pyb_call_impl(PyObject *callable, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw, PyGILState_STATE gstate)
{
    pyb_alias_ctx alias;
    pyb_alias_push(&alias);
    PyObject *ptup = PyTuple_New((Py_ssize_t)nargs);
    if (!ptup) { pyb_alias_pop(&alias); pyb_raise_from_pyerr(gstate); }
    for (int64_t i = 0; i < nargs; i++) {
        PyObject *pa = pyb_rt_to_py(args[i], 0);
        if (!pa) { pyb_alias_pop(&alias); Py_DECREF(ptup); pyb_raise_from_pyerr(gstate); }
        PyTuple_SET_ITEM(ptup, (Py_ssize_t)i, pa);
    }
    PyObject *pkw = NULL;
    if (nkw > 0) {
        pkw = PyDict_New();
        if (!pkw) { pyb_alias_pop(&alias); Py_DECREF(ptup); pyb_raise_from_pyerr(gstate); }
        for (int64_t i = 0; i < nkw; i++) {
            PyObject *pv = pyb_rt_to_py(kv[i], 0);
            if (!pv) { pyb_alias_pop(&alias); Py_DECREF(pkw); Py_DECREF(ptup); pyb_raise_from_pyerr(gstate); }
            int rc = PyDict_SetItemString(pkw, kn[i], pv);
            Py_DECREF(pv);
            if (rc < 0) { pyb_alias_pop(&alias); Py_DECREF(pkw); Py_DECREF(ptup); pyb_raise_from_pyerr(gstate); }
        }
    }
    PyObject *res = PyObject_Call(callable, ptup, pkw);
    if (!res) {
        pyb_alias_pop(&alias);
        Py_DECREF(ptup);
        Py_XDECREF(pkw);
        pyb_raise_from_pyerr(gstate);
    }
    rt_val out = pyb_py_to_rt(res, 0);
    pyb_alias_sync_and_pop(&alias);
    Py_DECREF(ptup);
    Py_XDECREF(pkw);
    Py_DECREF(res);
    PyGILState_Release(gstate);
    return out;
}

static rt_val pyb_call(rt_val v, rt_val *args, int64_t nargs)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *callable = rt_val_pyobj_ptr(v)->py;
    return pyb_call_impl(callable, args, nargs, NULL, NULL, 0, gstate);
}

static rt_val pyb_call_kw(rt_val v, rt_val *args, int64_t nargs, const char *const *kn, rt_val *kv, int64_t nkw)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *callable = rt_val_pyobj_ptr(v)->py;
    return pyb_call_impl(callable, args, nargs, kn, kv, nkw, gstate);
}

static rt_val pyb_call_method(rt_val recv, const rt_name *n, rt_val *args, int64_t nargs)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(recv)->py;
    PyObject *meth = PyObject_GetAttrString(obj, n->s.p);
    if (!meth) pyb_raise_from_pyerr(gstate);
    pyb_alias_ctx alias;
    pyb_alias_push(&alias);
    PyObject *ptup = PyTuple_New((Py_ssize_t)nargs);
    if (!ptup) { pyb_alias_pop(&alias); Py_DECREF(meth); pyb_raise_from_pyerr(gstate); }
    for (int64_t i = 0; i < nargs; i++) {
        PyObject *pa = pyb_rt_to_py(args[i], 0);
        if (!pa) { pyb_alias_pop(&alias); Py_DECREF(ptup); Py_DECREF(meth); pyb_raise_from_pyerr(gstate); }
        PyTuple_SET_ITEM(ptup, (Py_ssize_t)i, pa);
    }
    PyObject *res = PyObject_Call(meth, ptup, NULL);
    if (!res) {
        pyb_alias_pop(&alias);
        Py_DECREF(ptup);
        Py_DECREF(meth);
        pyb_raise_from_pyerr(gstate);
    }
    rt_val out = pyb_py_to_rt(res, 0);
    pyb_alias_sync_and_pop(&alias);
    Py_DECREF(ptup);
    Py_DECREF(meth);
    Py_DECREF(res);
    PyGILState_Release(gstate);
    return out;
}

static rt_val pyb_getitem(rt_val v, rt_val key)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *pkey = pyb_rt_to_py(key, 0);
    if (!pkey) pyb_raise_from_pyerr(gstate);
    PyObject *res = PyObject_GetItem(obj, pkey);
    Py_DECREF(pkey);
    if (!res) pyb_raise_from_pyerr(gstate);
    rt_val out = pyb_py_to_rt(res, 0);
    Py_DECREF(res);
    PyGILState_Release(gstate);
    return out;
}

static void pyb_setitem(rt_val v, rt_val key, rt_val val)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *pkey = pyb_rt_to_py(key, 0);
    if (!pkey) pyb_raise_from_pyerr(gstate);
    PyObject *pval = pyb_rt_to_py(val, 0);
    if (!pval) { Py_DECREF(pkey); pyb_raise_from_pyerr(gstate); }
    int rc = PyObject_SetItem(obj, pkey, pval);
    Py_DECREF(pkey);
    Py_DECREF(pval);
    if (rc < 0) pyb_raise_from_pyerr(gstate);
    PyGILState_Release(gstate);
}

static void pyb_delitem(rt_val v, rt_val key)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *pkey = pyb_rt_to_py(key, 0);
    if (!pkey) pyb_raise_from_pyerr(gstate);
    int rc = PyObject_DelItem(obj, pkey);
    Py_DECREF(pkey);
    if (rc < 0) pyb_raise_from_pyerr(gstate);
    PyGILState_Release(gstate);
}

static rt_val pyb_slice(rt_val v, rt_val a, rt_val b, rt_val c)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *pa = pyb_rt_to_py(a, 0);
    PyObject *pb = pa ? pyb_rt_to_py(b, 0) : NULL;
    PyObject *pc = pb ? pyb_rt_to_py(c, 0) : NULL;
    if (!pa || !pb || !pc) { Py_XDECREF(pa); Py_XDECREF(pb); Py_XDECREF(pc); pyb_raise_from_pyerr(gstate); }
    PyObject *sl = PySlice_New(pa, pb, pc);
    Py_DECREF(pa); Py_DECREF(pb); Py_DECREF(pc);
    if (!sl) pyb_raise_from_pyerr(gstate);
    PyObject *res = PyObject_GetItem(obj, sl);
    Py_DECREF(sl);
    if (!res) pyb_raise_from_pyerr(gstate);
    rt_val out = pyb_py_to_rt(res, 0);
    Py_DECREF(res);
    PyGILState_Release(gstate);
    return out;
}

static void pyb_setslice(rt_val v, rt_val a, rt_val b, rt_val c, rt_val val, bool del)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *pa = pyb_rt_to_py(a, 0);
    PyObject *pb = pa ? pyb_rt_to_py(b, 0) : NULL;
    PyObject *pc = pb ? pyb_rt_to_py(c, 0) : NULL;
    if (!pa || !pb || !pc) { Py_XDECREF(pa); Py_XDECREF(pb); Py_XDECREF(pc); pyb_raise_from_pyerr(gstate); }
    PyObject *sl = PySlice_New(pa, pb, pc);
    Py_DECREF(pa); Py_DECREF(pb); Py_DECREF(pc);
    if (!sl) pyb_raise_from_pyerr(gstate);
    int rc;
    if (del) {
        rc = PyObject_DelItem(obj, sl);
    } else {
        PyObject *pval = pyb_rt_to_py(val, 0);
        if (!pval) { Py_DECREF(sl); pyb_raise_from_pyerr(gstate); }
        rc = PyObject_SetItem(obj, sl, pval);
        Py_DECREF(pval);
    }
    Py_DECREF(sl);
    if (rc < 0) pyb_raise_from_pyerr(gstate);
    PyGILState_Release(gstate);
}

static rt_bool pyb_contains(rt_val c, rt_val item)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pc = rt_val_pyobj_ptr(c)->py;
    PyObject *pi = pyb_rt_to_py(item, 0);
    if (!pi) pyb_raise_from_pyerr(gstate);
    int r = PySequence_Contains(pc, pi);
    Py_DECREF(pi);
    if (r < 0) pyb_raise_from_pyerr(gstate);
    PyGILState_Release(gstate);
    return r != 0;
}

static rt_iter pyb_iter(rt_val v)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *pit = PyObject_GetIter(obj);
    if (!pit) pyb_raise_from_pyerr(gstate);
    rt_val wrapped = pyb_wrap_steal(pit);
    PyGILState_Release(gstate);
    rt_iter it;
    memset(&it, 0, sizeof it);
    it.kind = RT_IT_PYOBJ;
    it.u.py = rt_val_pyobj_ptr(wrapped);
    return it;
}

static rt_bool pyb_iter_next(rt_iter *it, rt_val *out)
{
    if (!it->u.py || !it->u.py->py) {
        it->kind = RT_IT_DONE;
        return false;
    }
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *item = PyIter_Next(it->u.py->py);
    if (!item) {
        if (PyErr_Occurred()) pyb_raise_from_pyerr(gstate);
        PyGILState_Release(gstate);
        it->kind = RT_IT_DONE;
        return false;
    }
    *out = pyb_py_to_rt(item, 0);
    Py_DECREF(item);
    PyGILState_Release(gstate);
    return true;
}

static rt_val pyb_next_builtin(rt_val it, int has_default, rt_val dflt)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pit = rt_val_pyobj_ptr(it)->py;
    if (!PyIter_Check(pit)) {
        const char *tn = Py_TYPE(pit)->tp_name;
        PyGILState_Release(gstate);
        rt_fail_fmt("TypeError", "'%s' object is not an iterator", tn ? tn : "object");
    }
    PyObject *item = PyIter_Next(pit);
    if (!item) {
        if (PyErr_Occurred()) pyb_raise_from_pyerr(gstate);
        PyGILState_Release(gstate);
        if (has_default) return dflt;
        rt_fail("StopIteration", "");
    }
    rt_val out = pyb_py_to_rt(item, 0);
    Py_DECREF(item);
    PyGILState_Release(gstate);
    return out;
}

static int pyb_cmp_code(int op)
{
    switch (op) {
    case RT_PYCMP_EQ: return Py_EQ;
    case RT_PYCMP_NE: return Py_NE;
    case RT_PYCMP_LT: return Py_LT;
    case RT_PYCMP_LE: return Py_LE;
    case RT_PYCMP_GT: return Py_GT;
    default: return Py_GE;
    }
}

static rt_val pyb_richcmp(int op, rt_val a, rt_val b)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pa = pyb_rt_to_py(a, 0);
    PyObject *pb = pa ? pyb_rt_to_py(b, 0) : NULL;
    if (!pa || !pb) { Py_XDECREF(pa); Py_XDECREF(pb); pyb_raise_from_pyerr(gstate); }
    PyObject *res = PyObject_RichCompare(pa, pb, pyb_cmp_code(op));
    Py_DECREF(pa);
    Py_DECREF(pb);
    if (!res) pyb_raise_from_pyerr(gstate);
    rt_val out = pyb_py_to_rt(res, 0);
    Py_DECREF(res);
    PyGILState_Release(gstate);
    return out;
}

static rt_bool pyb_cmp_bool(int op, rt_val a, rt_val b)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pa = pyb_rt_to_py(a, 0);
    PyObject *pb = pa ? pyb_rt_to_py(b, 0) : NULL;
    if (!pa || !pb) { Py_XDECREF(pa); Py_XDECREF(pb); pyb_raise_from_pyerr(gstate); }
    int r = PyObject_RichCompareBool(pa, pb, pyb_cmp_code(op));
    Py_DECREF(pa);
    Py_DECREF(pb);
    if (r < 0) pyb_raise_from_pyerr(gstate);
    PyGILState_Release(gstate);
    return r != 0;
}

static rt_val pyb_unary(int op, rt_val a)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pa = pyb_rt_to_py(a, 0);
    if (!pa) pyb_raise_from_pyerr(gstate);
    PyObject *res = NULL;
    switch (op) {
    case RT_PYU_NEG: res = PyNumber_Negative(pa); break;
    case RT_PYU_POS: res = PyNumber_Positive(pa); break;
    case RT_PYU_INVERT: res = PyNumber_Invert(pa); break;
    case RT_PYU_ABS: res = PyNumber_Absolute(pa); break;
    default: break;
    }
    Py_DECREF(pa);
    if (!res) pyb_raise_from_pyerr(gstate);
    rt_val out = pyb_py_to_rt(res, 0);
    Py_DECREF(res);
    PyGILState_Release(gstate);
    return out;
}

static rt_val pyb_binop(int op, rt_val a, rt_val b)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pa = pyb_rt_to_py(a, 0);
    PyObject *pb = pa ? pyb_rt_to_py(b, 0) : NULL;
    if (!pa || !pb) { Py_XDECREF(pa); Py_XDECREF(pb); pyb_raise_from_pyerr(gstate); }
    PyObject *res = NULL;
    switch (op) {
    case RT_PYOP_ADD: res = PyNumber_Add(pa, pb); break;
    case RT_PYOP_SUB: res = PyNumber_Subtract(pa, pb); break;
    case RT_PYOP_MUL: res = PyNumber_Multiply(pa, pb); break;
    case RT_PYOP_MATMUL: res = PyNumber_MatrixMultiply(pa, pb); break;
    case RT_PYOP_TRUEDIV: res = PyNumber_TrueDivide(pa, pb); break;
    case RT_PYOP_FLOORDIV: res = PyNumber_FloorDivide(pa, pb); break;
    case RT_PYOP_MOD: res = PyNumber_Remainder(pa, pb); break;
    case RT_PYOP_POW: res = PyNumber_Power(pa, pb, Py_None); break;
    case RT_PYOP_LSHIFT: res = PyNumber_Lshift(pa, pb); break;
    case RT_PYOP_RSHIFT: res = PyNumber_Rshift(pa, pb); break;
    case RT_PYOP_AND: res = PyNumber_And(pa, pb); break;
    case RT_PYOP_OR: res = PyNumber_Or(pa, pb); break;
    case RT_PYOP_XOR: res = PyNumber_Xor(pa, pb); break;
    case RT_PYOP_IADD: res = PyNumber_InPlaceAdd(pa, pb); break;
    case RT_PYOP_ISUB: res = PyNumber_InPlaceSubtract(pa, pb); break;
    case RT_PYOP_IMUL: res = PyNumber_InPlaceMultiply(pa, pb); break;
    case RT_PYOP_IMATMUL: res = PyNumber_InPlaceMatrixMultiply(pa, pb); break;
    case RT_PYOP_ITRUEDIV: res = PyNumber_InPlaceTrueDivide(pa, pb); break;
    case RT_PYOP_IFLOORDIV: res = PyNumber_InPlaceFloorDivide(pa, pb); break;
    case RT_PYOP_IMOD: res = PyNumber_InPlaceRemainder(pa, pb); break;
    case RT_PYOP_IPOW: res = PyNumber_InPlacePower(pa, pb, Py_None); break;
    case RT_PYOP_ILSHIFT: res = PyNumber_InPlaceLshift(pa, pb); break;
    case RT_PYOP_IRSHIFT: res = PyNumber_InPlaceRshift(pa, pb); break;
    case RT_PYOP_IAND: res = PyNumber_InPlaceAnd(pa, pb); break;
    case RT_PYOP_IOR: res = PyNumber_InPlaceOr(pa, pb); break;
    case RT_PYOP_IXOR: res = PyNumber_InPlaceXor(pa, pb); break;
    default: break;
    }
    Py_DECREF(pa);
    Py_DECREF(pb);
    if (!res) pyb_raise_from_pyerr(gstate);
    rt_val out = pyb_py_to_rt(res, 0);
    Py_DECREF(res);
    PyGILState_Release(gstate);
    return out;
}

static rt_val pyb_pow3(rt_val a, rt_val b, rt_val c)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pa = pyb_rt_to_py(a, 0);
    PyObject *pb = pa ? pyb_rt_to_py(b, 0) : NULL;
    PyObject *pc = pb ? pyb_rt_to_py(c, 0) : NULL;
    if (!pa || !pb || !pc) { Py_XDECREF(pa); Py_XDECREF(pb); Py_XDECREF(pc); pyb_raise_from_pyerr(gstate); }
    PyObject *res = PyNumber_Power(pa, pb, pc);
    Py_DECREF(pa); Py_DECREF(pb); Py_DECREF(pc);
    if (!res) pyb_raise_from_pyerr(gstate);
    rt_val out = pyb_py_to_rt(res, 0);
    Py_DECREF(res);
    PyGILState_Release(gstate);
    return out;
}

static rt_val pyb_with_enter(rt_val mgr)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pmgr = rt_val_pyobj_ptr(mgr)->py;
    PyObject *exit_m = PyObject_GetAttrString(pmgr, "__exit__");
    if (!exit_m) {
        PyErr_Clear();
        const char *tn = Py_TYPE(pmgr)->tp_name;
        PyGILState_Release(gstate);
        rt_fail_fmt("TypeError", "'%s' object does not support the context manager protocol (missed __exit__ method)", tn ? tn : "object");
    }
    Py_DECREF(exit_m);
    PyObject *enter_m = PyObject_GetAttrString(pmgr, "__enter__");
    if (!enter_m) {
        PyErr_Clear();
        const char *tn = Py_TYPE(pmgr)->tp_name;
        PyGILState_Release(gstate);
        rt_fail_fmt("TypeError", "'%s' object does not support the context manager protocol (missed __enter__ method)", tn ? tn : "object");
    }
    PyObject *res = PyObject_CallNoArgs(enter_m);
    Py_DECREF(enter_m);
    if (!res) pyb_raise_from_pyerr(gstate);
    rt_val out = pyb_py_to_rt(res, 0);
    Py_DECREF(res);
    PyGILState_Release(gstate);
    return out;
}

static rt_bool pyb_with_exit(rt_val mgr, rt_val exc)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pmgr = rt_val_pyobj_ptr(mgr)->py;
    PyObject *exit_m = PyObject_GetAttrString(pmgr, "__exit__");
    if (!exit_m) pyb_raise_from_pyerr(gstate);
    PyObject *pexc = NULL;
    PyObject *ptype = NULL;
    rt_val orig = rt_val_getattr_default(exc, rt_name_c("__canopy_pyexc__"), rt_val_none());
    if (rt_val_is_pyobj(orig) && rt_val_pyobj_ptr(orig)->py) {
        pexc = rt_val_pyobj_ptr(orig)->py;
        Py_INCREF(pexc);
        ptype = (PyObject *)Py_TYPE(pexc);
        Py_INCREF(ptype);
    } else {
        const char *ename = rt_val_is_obj(exc) && rt_val_obj_ptr(exc)->cls ? rt_val_obj_ptr(exc)->cls->name : "Exception";
        ptype = pyb_exc_class_for_name(ename);
        Py_INCREF(ptype);
        rt_str emsg = rt_val_to_str(exc);
        PyObject *pmsg = PyUnicode_FromStringAndSize(emsg.p, (Py_ssize_t)emsg.len);
        pexc = pmsg ? PyObject_CallOneArg(ptype, pmsg) : PyObject_CallNoArgs(ptype);
        Py_XDECREF(pmsg);
        if (!pexc) { PyErr_Clear(); Py_INCREF(Py_None); pexc = Py_None; }
    }
    PyObject *res = PyObject_CallFunctionObjArgs(exit_m, ptype, pexc, Py_None, NULL);
    Py_DECREF(exit_m);
    Py_DECREF(ptype);
    Py_DECREF(pexc);
    if (!res) pyb_raise_from_pyerr(gstate);
    int suppress = PyObject_IsTrue(res);
    Py_DECREF(res);
    if (suppress < 0) pyb_raise_from_pyerr(gstate);
    PyGILState_Release(gstate);
    return suppress != 0;
}

static rt_val pyb_with_exit_none(rt_val mgr)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pmgr = rt_val_pyobj_ptr(mgr)->py;
    PyObject *exit_m = PyObject_GetAttrString(pmgr, "__exit__");
    if (!exit_m) pyb_raise_from_pyerr(gstate);
    PyObject *res = PyObject_CallFunctionObjArgs(exit_m, Py_None, Py_None, Py_None, NULL);
    Py_DECREF(exit_m);
    if (!res) pyb_raise_from_pyerr(gstate);
    Py_DECREF(res);
    PyGILState_Release(gstate);
    return rt_val_none();
}

static rt_bool pyb_isinstance(rt_val v, rt_val spec)
{
    if (rt_val_is_class(spec)) {
        rt_class *sc = rt_val_class_ptr(spec);
        if (sc == &rt_type_object) return true;
        PyObject *bt = pyb_builtin_class_to_py(sc);
        if (!bt) return false;
        PyGILState_STATE gstate = PyGILState_Ensure();
        PyObject *pv = pyb_rt_to_py(v, 0);
        if (!pv) pyb_raise_from_pyerr(gstate);
        int r = PyObject_IsInstance(pv, bt);
        Py_DECREF(pv);
        if (r < 0) pyb_raise_from_pyerr(gstate);
        PyGILState_Release(gstate);
        return r != 0;
    }
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *ps = pyb_rt_to_py(spec, 0);
    if (!ps) pyb_raise_from_pyerr(gstate);
    if (ps == (PyObject *)&PyBaseObject_Type) { Py_DECREF(ps); PyGILState_Release(gstate); return true; }
    if (rt_val_is_class(v) && ps == (PyObject *)&PyType_Type) { Py_DECREF(ps); PyGILState_Release(gstate); return true; }
    PyObject *pv = pyb_rt_to_py(v, 0);
    if (!pv) { Py_DECREF(ps); pyb_raise_from_pyerr(gstate); }
    int r = PyObject_IsInstance(pv, ps);
    Py_DECREF(pv);
    Py_DECREF(ps);
    if (r < 0) pyb_raise_from_pyerr(gstate);
    PyGILState_Release(gstate);
    return r != 0;
}

static rt_bool pyb_isinstance_kind(rt_val v, int kind)
{
    PyObject *target = NULL;
    switch (kind) {
    case RT_T_INT: case RT_T_BIG: target = (PyObject *)&PyLong_Type; break;
    case RT_T_FLOAT: target = (PyObject *)&PyFloat_Type; break;
    case RT_T_BOOL: target = (PyObject *)&PyBool_Type; break;
    case RT_T_STR: target = (PyObject *)&PyUnicode_Type; break;
    case RT_T_BYTES: target = (PyObject *)&PyBytes_Type; break;
    case RT_T_BYTEARRAY: target = (PyObject *)&PyByteArray_Type; break;
    case RT_T_MEMVIEW: target = (PyObject *)&PyMemoryView_Type; break;
    case RT_T_COMPLEX: target = (PyObject *)&PyComplex_Type; break;
    case RT_T_LIST: target = (PyObject *)&PyList_Type; break;
    case RT_T_TUPLE: target = (PyObject *)&PyTuple_Type; break;
    case RT_T_DICT: target = (PyObject *)&PyDict_Type; break;
    case RT_T_SET: target = (PyObject *)&PySet_Type; break;
    case RT_T_RANGE: target = (PyObject *)&PyRange_Type; break;
    default: return false;
    }
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pv = rt_val_pyobj_ptr(v)->py;
    int r = pv ? PyObject_IsInstance(pv, target) : 0;
    if (r < 0) pyb_raise_from_pyerr(gstate);
    PyGILState_Release(gstate);
    return r != 0;
}

static rt_bool pyb_issubclass(rt_val c, rt_val spec)
{
    if (rt_val_is_pyobj(c) && rt_val_is_class(spec)) {
        PyGILState_STATE gstate = PyGILState_Ensure();
        PyObject *pc = rt_val_pyobj_ptr(c)->py;
        if (!pc || !PyType_Check(pc)) {
            PyGILState_Release(gstate);
            rt_fail("TypeError", "issubclass() arg 1 must be a class");
        }
        rt_class *sc = rt_val_class_ptr(spec);
        if (sc == &rt_type_object) { PyGILState_Release(gstate); return true; }
        PyObject *bt = pyb_builtin_class_to_py(sc);
        if (!bt && (strcmp(sc->name, "Generic") == 0 || strcmp(sc->name, "Protocol") == 0)) {
            rt_val smod = rt_val_getattr_default(spec, rt_name_c("__module__"), rt_val_none());
            if (rt_val_is_str(smod) && rt_val_str_ptr(smod)->len == 6 && memcmp(rt_val_str_ptr(smod)->p, "typing", 6) == 0) {
                PyObject *py_typing = PyImport_ImportModule("typing");
                if (py_typing) {
                    PyObject *py_cls = PyObject_GetAttrString(py_typing, sc->name);
                    Py_DECREF(py_typing);
                    if (py_cls) {
                        int r = PyObject_IsSubclass(pc, py_cls);
                        Py_DECREF(py_cls);
                        if (r < 0) pyb_raise_from_pyerr(gstate);
                        PyGILState_Release(gstate);
                        return r != 0;
                    }
                    PyErr_Clear();
                } else {
                    PyErr_Clear();
                }
            }
        }
        if (!bt) { PyGILState_Release(gstate); return false; }
        int r = PyObject_IsSubclass(pc, bt);
        if (r < 0) pyb_raise_from_pyerr(gstate);
        PyGILState_Release(gstate);
        return r != 0;
    }
    if (rt_val_is_class(c) && rt_val_is_pyobj(spec)) {
        rt_class *cc = rt_val_class_ptr(c);
        (void)rt_class_is_subclass(cc, &rt_type_object);
        PyGILState_STATE gstate = PyGILState_Ensure();
        PyObject *ps = rt_val_pyobj_ptr(spec)->py;
        if (!ps) {
            PyGILState_Release(gstate);
            rt_fail("TypeError", "issubclass() arg 2 must be a class, a tuple of classes, or a union");
        }
        PyObject *bt = pyb_builtin_class_to_py(cc);
        if (bt) {
            int r = PyObject_IsSubclass(bt, ps);
            if (r < 0) pyb_raise_from_pyerr(gstate);
            PyGILState_Release(gstate);
            return r != 0;
        }
        int matched = 0;
        int checked = 0;
        for (int32_t i = 0; i < cc->nmro; i++) {
            PyObject *mbt = pyb_builtin_class_to_py(cc->mro[i]);
            if (!mbt) continue;
            checked = 1;
            int r = PyObject_IsSubclass(mbt, ps);
            if (r < 0) pyb_raise_from_pyerr(gstate);
            if (r) { matched = 1; break; }
        }
        if (!checked) {
            int r = PyObject_IsSubclass((PyObject *)&PyBaseObject_Type, ps);
            if (r < 0) pyb_raise_from_pyerr(gstate);
            matched = r != 0;
        }
        PyGILState_Release(gstate);
        return matched != 0;
    }
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pc = pyb_rt_to_py(c, 0);
    PyObject *ps = pc ? pyb_rt_to_py(spec, 0) : NULL;
    if (!pc || !ps) { Py_XDECREF(pc); Py_XDECREF(ps); pyb_raise_from_pyerr(gstate); }
    int r = PyObject_IsSubclass(pc, ps);
    Py_DECREF(pc);
    Py_DECREF(ps);
    if (r < 0) pyb_raise_from_pyerr(gstate);
    PyGILState_Release(gstate);
    return r != 0;
}

static rt_bool pyb_is_type(rt_val v)
{
    if (!rt_val_is_pyobj(v)) return false;
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    rt_bool r = obj && PyType_Check(obj);
    PyGILState_Release(gstate);
    return r;
}

static rt_bool pyb_is_union(rt_val v)
{
    if (!rt_val_is_pyobj(v)) return false;
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    rt_bool r = obj && Py_TYPE(obj)->tp_name && strcmp(Py_TYPE(obj)->tp_name, "types.UnionType") == 0;
    PyGILState_Release(gstate);
    return r;
}

static rt_bool pyb_is_unionable(rt_val v)
{
    if (!rt_val_is_pyobj(v)) return false;
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    rt_bool r = false;
    if (obj) {
        if (PyType_Check(obj)) r = true;
        else if (Py_TYPE(obj)->tp_name && (strcmp(Py_TYPE(obj)->tp_name, "types.UnionType") == 0 || strcmp(Py_TYPE(obj)->tp_name, "types.GenericAlias") == 0)) r = true;
    }
    PyGILState_Release(gstate);
    return r;
}

static rt_bool pyb_exc_match(rt_val exc, rt_val spec)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pspec = rt_val_pyobj_ptr(spec)->py;
    if (!pspec || !(PyExceptionClass_Check(pspec))) {
        PyGILState_Release(gstate);
        rt_fail("TypeError", "catching classes that do not inherit from BaseException is not allowed");
    }
    rt_val orig = rt_val_getattr_default(exc, rt_name_c("__canopy_pyexc__"), rt_val_none());
    int match = 0;
    if (rt_val_is_pyobj(orig) && rt_val_pyobj_ptr(orig)->py) {
        match = PyErr_GivenExceptionMatches(rt_val_pyobj_ptr(orig)->py, pspec);
    } else if (rt_val_is_obj(exc) && rt_val_obj_ptr(exc)->cls) {
        PyObject *pcls = pyb_exc_class_for_name(rt_val_obj_ptr(exc)->cls->name);
        match = PyErr_GivenExceptionMatches(pcls, pspec);
    }
    PyGILState_Release(gstate);
    return match != 0;
}

static rt_val pyb_dir_list(rt_val v)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *lst = PyObject_Dir(obj);
    if (!lst) pyb_raise_from_pyerr(gstate);
    rt_val out = pyb_py_to_rt(lst, 0);
    Py_DECREF(lst);
    PyGILState_Release(gstate);
    return out;
}

static rt_val pyb_to_int(rt_val v)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *res = PyNumber_Long(obj);
    if (!res) pyb_raise_from_pyerr(gstate);
    rt_val out = pyb_pylong_to_rt(res);
    Py_DECREF(res);
    PyGILState_Release(gstate);
    return out;
}

static rt_val pyb_to_float(rt_val v)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *res = PyNumber_Float(obj);
    if (!res) pyb_raise_from_pyerr(gstate);
    double d = PyFloat_AsDouble(res);
    Py_DECREF(res);
    if (d == -1.0 && PyErr_Occurred()) pyb_raise_from_pyerr(gstate);
    PyGILState_Release(gstate);
    return rt_val_float(d);
}

static rt_val pyb_to_index(rt_val v)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *res = PyNumber_Index(obj);
    if (!res) pyb_raise_from_pyerr(gstate);
    rt_val out = pyb_pylong_to_rt(res);
    Py_DECREF(res);
    PyGILState_Release(gstate);
    return out;
}

static rt_bool pyb_callable(rt_val v)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    int r = obj ? PyCallable_Check(obj) : 0;
    PyGILState_Release(gstate);
    return r != 0;
}

static rt_val pyb_divmod(rt_val a, rt_val b)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *pa = pyb_rt_to_py(a, 0);
    PyObject *pb = pa ? pyb_rt_to_py(b, 0) : NULL;
    if (!pa || !pb) { Py_XDECREF(pa); Py_XDECREF(pb); pyb_raise_from_pyerr(gstate); }
    PyObject *res = PyNumber_Divmod(pa, pb);
    Py_DECREF(pa);
    Py_DECREF(pb);
    if (!res) pyb_raise_from_pyerr(gstate);
    rt_val out = pyb_py_to_rt(res, 0);
    Py_DECREF(res);
    PyGILState_Release(gstate);
    return out;
}

static rt_val pyb_round_val(rt_val *args, int64_t nargs)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *builtins = PyEval_GetBuiltins();
    PyObject *rfn = builtins ? PyDict_GetItemString(builtins, "round") : NULL;
    if (!rfn) {
        PyGILState_Release(gstate);
        rt_fail("RuntimeError", "cannot locate builtins.round");
    }
    return pyb_call_impl(rfn, args, nargs, NULL, NULL, 0, gstate);
}

static rt_iter pyb_reversed_iter(rt_val v)
{
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject *builtins = PyEval_GetBuiltins();
    PyObject *rfn = builtins ? PyDict_GetItemString(builtins, "reversed") : NULL;
    PyObject *obj = rt_val_pyobj_ptr(v)->py;
    PyObject *pit = (rfn && obj) ? PyObject_CallOneArg(rfn, obj) : NULL;
    if (!pit) pyb_raise_from_pyerr(gstate);
    rt_val wrapped = pyb_wrap_steal(pit);
    PyGILState_Release(gstate);
    rt_iter it;
    memset(&it, 0, sizeof it);
    it.kind = RT_IT_PYOBJ;
    it.u.py = rt_val_pyobj_ptr(wrapped);
    return it;
}

static const rt_pybridge_ops_t pyb_ops_table = {
    .type_name = pyb_type_name,
    .type_obj = pyb_type_obj,
    .is_same = pyb_is_same,
    .truthy = pyb_truthy,
    .len = pyb_len,
    .hash = pyb_hash,
    .to_str = pyb_to_str,
    .to_repr = pyb_to_repr,
    .format = pyb_format,
    .getattr = pyb_getattr,
    .setattr = pyb_setattr,
    .delattr = pyb_delattr,
    .call = pyb_call,
    .call_kw = pyb_call_kw,
    .call_method = pyb_call_method,
    .getitem = pyb_getitem,
    .setitem = pyb_setitem,
    .delitem = pyb_delitem,
    .slice = pyb_slice,
    .setslice = pyb_setslice,
    .contains = pyb_contains,
    .iter = pyb_iter,
    .iter_next = pyb_iter_next,
    .next_builtin = pyb_next_builtin,
    .richcmp = pyb_richcmp,
    .cmp_bool = pyb_cmp_bool,
    .unary = pyb_unary,
    .binop = pyb_binop,
    .pow3 = pyb_pow3,
    .with_enter = pyb_with_enter,
    .with_exit = pyb_with_exit,
    .with_exit_none = pyb_with_exit_none,
    .isinstance = pyb_isinstance,
    .isinstance_kind = pyb_isinstance_kind,
    .issubclass = pyb_issubclass,
    .is_type = pyb_is_type,
    .is_union = pyb_is_union,
    .is_unionable = pyb_is_unionable,
    .try_import = pyb_try_import,
    .exc_match = pyb_exc_match,
    .dir_list = pyb_dir_list,
    .to_int = pyb_to_int,
    .to_float = pyb_to_float,
    .to_index = pyb_to_index,
    .callable = pyb_callable,
    .divmod = pyb_divmod,
    .round_val = pyb_round_val,
    .reversed_iter = pyb_reversed_iter,
    .drain_dead = pyb_drain_dead,
    .shutdown = pyb_shutdown,
};
