/* canopy runtime, part 5b: exceptions (milestone 5; docs/DESIGN.md "Exceptions", data layout in rt.h). Included by rt.c after rt_obj.inc.
 *
 * Built-in exception classes are C in CPython too (Objects/exceptions.c), so they live here. Throwing is a longjmp to the innermost
 * rt_try frame (generated code pushes one per `try` statement); rt_fail and every other runtime error end in rt_throw, so every error
 * canopy raised before is now catchable. With no frame the exception is uncaught: the last traceback line goes to stderr, exit code 1. */

/* rt_try_top, rt_cur_exc, rt_handled live in rt_thread_state (rt.h). */

static rt_field exc_fields[] = {
    RT_FIELD("args", offsetof(struct rt_exc, args), -1),
    RT_FIELD("__cause__", offsetof(struct rt_exc, cause), -1),
    RT_FIELD("__context__", offsetof(struct rt_exc, context), -1),
    RT_FIELD("__suppress_context__", offsetof(struct rt_exc, suppress), -1),
};
static rt_slot exc_slots[] = { RT_SLOT("__init__"), RT_SLOT("__str__"), RT_SLOT("__repr__"), RT_SLOT("with_traceback") };

rt_class rt_exc_BaseException = { "BaseException", exc_fields, 4, exc_slots, 4, NULL, 0, sizeof(struct rt_exc), NULL, NULL, RT_CLS_BUILTIN | RT_CLS_GC_EXACT | RT_CLS_GC_VALS(5), NULL, 0, NULL, 0, 1, NULL, NULL };

typedef struct rt_tb_obj {
    rt_obj hdr;
    rt_val tb_frame;
    rt_val tb_next;
    rt_val tb_lineno;
    rt_val tb_lasti;
} rt_tb_obj;

static rt_field tb_fields[] = {
    RT_FIELD("tb_frame", offsetof(rt_tb_obj, tb_frame), -1),
    RT_FIELD("tb_lineno", offsetof(rt_tb_obj, tb_lineno), -1),
    RT_FIELD("tb_lasti", offsetof(rt_tb_obj, tb_lasti), -1),
};
rt_class rt_type_traceback = {
    .name = "traceback", .fields = tb_fields, .nfields = 3, .size = sizeof(rt_tb_obj),
    .ready = RT_CLS_BUILTIN | RT_CLS_GC_EXACT | RT_CLS_GC_VALS(4),
};

static rt_val frame_clear_fn(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "frame.clear() takes no arguments (%lld given)", (long long)(n - 1));
    (void)a;
    return rt_val_none();
}
static rt_func frame_fn_clear = { .fn = frame_clear_fn, .name = "frame.clear", .nparams = 1 };
static rt_slot frame_slots[] = { RT_SLOT_FN("clear", frame_fn_clear) };
rt_class rt_type_frame = { .name = "frame", .slots = frame_slots, .nslots = 1, .size = sizeof(rt_obj), .ready = RT_CLS_BUILTIN };

#define RT_EXC_TB_LAZY rt_val_int(1)

static rt_val rt_tb_new_default(void)
{
    rt_obj *co = rt_obj_new(&rt_type_code, sizeof(rt_obj));
    rt_val empty_t = rt_val_tuple(rt_tuple_empty());
    rt_obj_extra_put(co, rt_name_c("co_filename"), rt_val_str(RT_STR("<compiled>")));
    rt_obj_extra_put(co, rt_name_c("co_name"), rt_val_str(RT_STR("<module>")));
    rt_obj_extra_put(co, rt_name_c("co_qualname"), rt_val_str(RT_STR("<module>")));
    rt_obj_extra_put(co, rt_name_c("co_firstlineno"), rt_val_int(1));
    rt_obj_extra_put(co, rt_name_c("co_argcount"), rt_val_int(0));
    rt_obj_extra_put(co, rt_name_c("co_posonlyargcount"), rt_val_int(0));
    rt_obj_extra_put(co, rt_name_c("co_kwonlyargcount"), rt_val_int(0));
    rt_obj_extra_put(co, rt_name_c("co_nlocals"), rt_val_int(0));
    rt_obj_extra_put(co, rt_name_c("co_flags"), rt_val_int(0));
    rt_obj_extra_put(co, rt_name_c("co_varnames"), empty_t);
    rt_obj_extra_put(co, rt_name_c("co_consts"), empty_t);
    rt_obj_extra_put(co, rt_name_c("co_names"), empty_t);
    rt_obj_extra_put(co, rt_name_c("co_freevars"), empty_t);
    rt_obj_extra_put(co, rt_name_c("co_cellvars"), empty_t);
    rt_obj_extra_put(co, rt_name_c("co_code"), rt_bytes_lit("", 0));

    rt_dict *fg = rt_dict_new();
    rt_dict_set(fg, rt_val_str(RT_STR("__name__")), rt_val_str(RT_STR("__main__")));
    rt_obj *fr = rt_obj_new(&rt_type_frame, sizeof(rt_obj));
    rt_obj_extra_put(fr, rt_name_c("f_code"), rt_val_obj(co));
    rt_obj_extra_put(fr, rt_name_c("f_locals"), rt_val_dict(rt_dict_new()));
    rt_obj_extra_put(fr, rt_name_c("f_globals"), rt_val_dict(fg));
    rt_obj_extra_put(fr, rt_name_c("f_builtins"), rt_val_dict(rt_dict_new()));
    rt_obj_extra_put(fr, rt_name_c("f_back"), rt_val_none());
    rt_obj_extra_put(fr, rt_name_c("f_lineno"), rt_val_int(1));
    rt_obj_extra_put(fr, rt_name_c("f_lasti"), rt_val_int(0));

    rt_tb_obj *tb = (rt_tb_obj *)rt_obj_new(&rt_type_traceback, sizeof *tb);
    tb->tb_frame = rt_val_obj(fr);
    tb->tb_next = rt_val_none();
    tb->tb_lineno = rt_val_int(1);
    tb->tb_lasti = rt_val_int(0);
    return rt_val_obj(&tb->hdr);
}

static rt_val tb_next_get(rt_val *a, int64_t n)
{
    if (n != 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &rt_type_traceback))
        rt_fail("TypeError", "descriptor 'tb_next' requires a 'traceback' object");
    return ((rt_tb_obj *)rt_val_obj_ptr(a[0]))->tb_next;
}

static rt_val tb_next_set(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &rt_type_traceback))
        rt_fail("TypeError", "descriptor 'tb_next' requires a 'traceback' object");
    rt_tb_obj *self = (rt_tb_obj *)rt_val_obj_ptr(a[0]);
    rt_val v = a[1];
    if (!rt_val_is_none(v)) {
        if (!rt_val_is_obj(v) || !rt_class_is_subclass(rt_val_obj_ptr(v)->cls, &rt_type_traceback))
            rt_fail_fmt("TypeError", "expected traceback object, got '%s'", tag_name(v));
        rt_val cur = v;
        while (rt_val_is_obj(cur)) {
            if (rt_val_obj_ptr(cur) == &self->hdr) rt_fail("ValueError", "traceback loop detected");
            cur = ((rt_tb_obj *)rt_val_obj_ptr(cur))->tb_next;
        }
    }
    self->tb_next = v;
    rt_gc_wb_val(&self->tb_next, v);
    return rt_val_none();
}

static rt_val exc_tb_get_impl(struct rt_exc *e)
{
    if (rt_val_is_int(e->tb)) {
        rt_val tb = rt_tb_new_default();
        e->tb = tb;
        rt_gc_wb_val(&e->tb, tb);
        return tb;
    }
    return e->tb;
}

static void exc_tb_set_val(struct rt_exc *e, rt_val tb)
{
    if (!rt_val_is_none(tb) && !(rt_val_is_obj(tb) && rt_class_is_subclass(rt_val_obj_ptr(tb)->cls, &rt_type_traceback)))
        rt_fail("TypeError", "__traceback__ must be a traceback or None");
    e->tb = tb;
    rt_gc_wb_val(&e->tb, tb);
}

rt_val rt_exc_get_tb(rt_val exc)
{
    if (!rt_exc_inited) rt_exc_init();
    if (!rt_val_is_obj(exc) || !rt_class_is_subclass(rt_val_obj_ptr(exc)->cls, &rt_exc_BaseException))
        return rt_val_none();
    return exc_tb_get_impl((struct rt_exc *)rt_val_obj_ptr(exc));
}
#define RT_EXC_DEF(n, b) static rt_class *rt_bases_##n[1] = { &rt_exc_##b };                                                        \
    rt_class rt_exc_##n = { #n, NULL, 0, NULL, 0, NULL, 0, sizeof(struct rt_exc), NULL, NULL, RT_CLS_BUILTIN, rt_bases_##n, 1, NULL, 0, 1, NULL, NULL };
RT_EXC_LIST(RT_EXC_DEF)
#undef RT_EXC_DEF

typedef struct { const char *name; rt_class *cls; } exc_ent;
static const exc_ent exc_tab[] = {
    { "BaseException", &rt_exc_BaseException },
#define RT_EXC_ENT(n, b) { #n, &rt_exc_##n },
    RT_EXC_LIST(RT_EXC_ENT)
#undef RT_EXC_ENT
};

/* ---------- OSError (Objects/exceptions.c: OSError_new, oserror_parse_args, oserror_init, OSError_str) ----------
 * OSError(errno, strerror[, filename[, winerror[, filename2]]]) with 2 to 5 arguments sets the attributes errno and strerror (and filename
 * and filename2 when a filename other than None is given, which also cuts args to (errno, strerror)); a call of OSError itself returns the
 * subclass that errno names (FileNotFoundError for ENOENT, PermissionError for EACCES and EPERM, ...), and str() is
 * '[Errno N] strerror' or '[Errno N] strerror: 'filename'' (' -> 'filename2'' after it). winerror is a Windows attribute: read and
 * ignored, as CPython does elsewhere. The attributes live in the instance table (every OSError instance has the four, None by default),
 * so the instance struct is still struct rt_exc and user subclasses keep their layout.
 * A subclass with its own __init__ (and no __new__, which canopy rejects) is built by OSError.__init__ instead: __new__ leaves args empty
 * (CPython's oserror_use_init). */
enum { OSE_ERRNO, OSE_STRERROR, OSE_FILENAME, OSE_FILENAME2, OSE_PAIR, OSE_WRITTEN, OSE_COUNT };
static const rt_name *ose_names[OSE_COUNT];

static const rt_name *ose_id(int k)
{
    static const char *const text[OSE_COUNT] = { "errno", "strerror", "filename", "filename2", "\1pair", "characters_written" };
    if (!ose_names[k]) ose_names[k] = rt_name_c(text[k]);
    return ose_names[k];
}

static bool ose_has(rt_val e, int k) { return rt_obj_extra_get(rt_val_obj_ptr(e), ose_id(k), NULL); }

static rt_val ose_get(rt_val e, int k)
{
    rt_val v;
    return rt_obj_extra_get(rt_val_obj_ptr(e), ose_id(k), &v) ? v : rt_val_none();
}

static void ose_put(rt_val e, int k, rt_val v) { rt_obj_extra_put(rt_val_obj_ptr(e), ose_id(k), v); }

static void ose_blank(rt_val e)
{
    for (int k = OSE_ERRNO; k <= OSE_FILENAME2; k++) ose_put(e, k, rt_val_none());
}

typedef struct { int code; rt_class *cls; } ose_map_ent;
static const ose_map_ent ose_map[] = {            /* CPython's errnomap */
    { EAGAIN, &rt_exc_BlockingIOError },
#ifdef EALREADY
    { EALREADY, &rt_exc_BlockingIOError },
#endif
#ifdef EINPROGRESS
    { EINPROGRESS, &rt_exc_BlockingIOError },
#endif
#ifdef EWOULDBLOCK
    { EWOULDBLOCK, &rt_exc_BlockingIOError },
#endif
    { EPIPE, &rt_exc_BrokenPipeError },
#ifdef ESHUTDOWN
    { ESHUTDOWN, &rt_exc_BrokenPipeError },
#endif
    { ECHILD, &rt_exc_ChildProcessError },
    { ECONNABORTED, &rt_exc_ConnectionAbortedError },
    { ECONNREFUSED, &rt_exc_ConnectionRefusedError },
    { ECONNRESET, &rt_exc_ConnectionResetError },
    { EEXIST, &rt_exc_FileExistsError },
    { ENOENT, &rt_exc_FileNotFoundError },
    { EISDIR, &rt_exc_IsADirectoryError },
    { ENOTDIR, &rt_exc_NotADirectoryError },
    { EINTR, &rt_exc_InterruptedError },
    { EACCES, &rt_exc_PermissionError },
    { EPERM, &rt_exc_PermissionError },
    { ESRCH, &rt_exc_ProcessLookupError },
    { ETIMEDOUT, &rt_exc_TimeoutError },
};

static rt_class *ose_class_for(rt_val code)
{
    if (!rt_val_is_int(code) && !rt_val_is_bool(code)) return &rt_exc_OSError;
    for (size_t i = 0; i < sizeof ose_map / sizeof ose_map[0]; i++) if ((rt_int)ose_map[i].code == rt_val_i48(code)) return ose_map[i].cls;
    return &rt_exc_OSError;
}

static rt_val oserror_init_fn(rt_val *a, int64_t n);
static rt_val exc_blank(rt_class *c);

/* CPython's oserror_use_init: the first __init__ along the mro is not OSError's own */
static bool ose_use_init(rt_class *c)
{
    static const rt_name *init_name;
    if (!init_name) init_name = rt_name_c("__init__");
    rt_val fn;
    return mro_method(c, init_name, &fn) && !(rt_val_is_func(fn) && rt_val_func_ptr(fn)->fn == oserror_init_fn);
}

/* oserror_parse_args + oserror_init for the arguments args[0..nargs-1] of the instance e */
static void ose_fill(rt_val e, int64_t nargs, rt_val *args)
{
    struct rt_exc *x = (struct rt_exc *)rt_val_obj_ptr(e);
    ose_blank(e);
    x->args = nargs > 0 ? rt_val_tuple(rt_tuple_from(nargs, args)) : rt_val_tuple(rt_tuple_empty());
    if (nargs < 2 || nargs > 5) return;
    rt_val fn = nargs > 2 ? args[2] : rt_val_none();
    rt_val fn2 = nargs > 4 ? args[4] : rt_val_none();
    if (!rt_val_is_none(fn)) {
        if (rt_val_obj_ptr(e)->cls == &rt_exc_BlockingIOError && (rt_val_is_int(fn) || rt_val_is_bool(fn) || rt_val_is_float(fn))) {
            if (rt_val_is_float(fn)) rt_fail("TypeError", "'float' object cannot be interpreted as an integer");
            ose_put(e, OSE_WRITTEN, rt_val_int(rt_val_i48(fn)));          /* BlockingIOError's third argument: characters written */
        } else {
            ose_put(e, OSE_FILENAME, fn);
            if (!rt_val_is_none(fn2)) ose_put(e, OSE_FILENAME2, fn2);
            x->args = rt_val_tuple(rt_tuple_from(2, args));
        }
    }
    ose_put(e, OSE_ERRNO, args[0]);
    ose_put(e, OSE_STRERROR, args[1]);
    ose_put(e, OSE_PAIR, rt_val_bool(true));
}

rt_val oserror_new(rt_class *c, rt_val *args, int64_t nargs)
{
    if (!rt_exc_inited) rt_exc_init();
    if (ose_use_init(c)) return exc_blank(c);
    rt_class *t = c;
    if (c == &rt_exc_OSError && nargs >= 2 && nargs <= 5) t = ose_class_for(args[0]);
    rt_val e = exc_blank(t);
    ose_fill(e, nargs, args);
    return e;
}

static rt_class *exc_by_name(const char *name)
{
    for (size_t i = 0; i < sizeof exc_tab / sizeof exc_tab[0]; i++) if (strcmp(exc_tab[i].name, name) == 0) return exc_tab[i].cls;
    return &rt_exc_RuntimeError;      /* an error name the runtime does not know (it never happens in a released runtime) */
}

static rt_val exc_blank(rt_class *c)
{
    class_ready(c);
    size_t sz = c->size < sizeof(struct rt_exc) ? sizeof(struct rt_exc) : c->size;
    struct rt_exc *e = (struct rt_exc *)rt_obj_new(c, sz);
    e->args = rt_val_tuple(rt_tuple_empty());
    e->cause = e->context = e->tb = rt_val_none();
    e->suppress = rt_val_bool(false);
    rt_val v = rt_val_obj(&e->hdr);
    if (rt_class_is_subclass(c, &rt_exc_OSError)) ose_blank(v);
    return v;
}

rt_val rt_exc_make(rt_class *c, int64_t n, rt_val *args)
{
    return exc_new_instance(c, args, n);
}

rt_val exc_new_instance(rt_class *c, rt_val *args, int64_t nargs)      /* the allocation step of class_construct for an exception class */
{
    if (!rt_exc_inited) rt_exc_init();
    class_ready(c);
    if (rt_class_is_subclass(c, &rt_exc_OSError)) return oserror_new(c, args, nargs);
    rt_val e = exc_blank(c);
    if (nargs > 0) ((struct rt_exc *)rt_val_obj_ptr(e))->args = rt_val_tuple(rt_tuple_from(nargs, args));
    if (rt_class_is_subclass(c, &rt_exc_ImportError)) {
        rt_obj_extra_put(rt_val_obj_ptr(e), rt_name_c("name"), rt_val_none());
        rt_obj_extra_put(rt_val_obj_ptr(e), rt_name_c("path"), rt_val_none());
        rt_obj_extra_put(rt_val_obj_ptr(e), rt_name_c("msg"), nargs == 1 ? args[0] : rt_val_none());
    }
    if (rt_class_is_subclass(c, &rt_exc_NameError)) {
        rt_val nm = rt_val_none();
        if (nargs >= 1 && rt_val_is_str(args[0])) {
            const rt_str *s = rt_val_str_ptr(args[0]);
            const char *q1 = NULL;
            if (s->p && s->len >= 7 && memcmp(s->p, "name '", 6) == 0) q1 = s->p + 6;
            if (q1) {
                const char *end = s->p + s->len;
                const char *q2 = (const char *)memchr(q1, '\'', (size_t)(end - q1));
                if (q2 && q2 > q1) nm = rt_val_str(make_str(q1, (size_t)(q2 - q1)));
            }
        }
        rt_obj_extra_put(rt_val_obj_ptr(e), rt_name_c("name"), nm);
    }
    if (rt_class_is_subclass(c, &rt_exc_AttributeError)) {
        rt_val nm = rt_val_none();
        rt_val obj = rt_val_none();
        rt_thread_state *ts = rt_tls_get();
        if (ts->has_attr_err_obj) {
            obj = ts->attr_err_obj;
            ts->has_attr_err_obj = false;
            ts->attr_err_obj = rt_val_none();
        }
        if (nargs >= 1 && rt_val_is_str(args[0])) {
            const rt_str *s = rt_val_str_ptr(args[0]);
            const char *needle = "has no attribute '";
            const size_t nlen = 18;
            if (s->p && (size_t)s->len > nlen) {
                for (int64_t i = 0; i + (int64_t)nlen < s->len; i++) {
                    if (memcmp(s->p + i, needle, nlen) == 0) {
                        const char *q1 = s->p + i + nlen;
                        const char *end = s->p + s->len;
                        const char *q2 = (const char *)memchr(q1, '\'', (size_t)(end - q1));
                        if (q2 && q2 > q1) nm = rt_val_str(make_str(q1, (size_t)(q2 - q1)));
                        break;
                    }
                }
            }
        }
        rt_obj_extra_put(rt_val_obj_ptr(e), rt_name_c("name"), nm);
        rt_obj_extra_put(rt_val_obj_ptr(e), rt_name_c("obj"), obj);
    }
    return e;
}

/* ---------- the methods of BaseException ---------- */

static struct rt_exc *exc_self(rt_val v)
{
    if (!rt_val_is_obj(v) || !rt_class_is_subclass(rt_val_obj_ptr(v)->cls, &rt_exc_BaseException))
        rt_fail_fmt("TypeError", "descriptor requires a 'BaseException' object but received '%s'", tag_name(v));
    return (struct rt_exc *)rt_val_obj_ptr(v);
}

static rt_val exc_init_fn(rt_val *a, int64_t n)
{
    if (n < 1) rt_fail("TypeError", "descriptor '__init__' of 'BaseException' object needs an argument");
    struct rt_exc *e = exc_self(a[0]);
    e->args = rt_val_tuple(rt_tuple_from(n - 1, a + 1));
    return rt_val_none();
}

static rt_str exc_str(rt_val self)
{
    struct rt_exc *e = exc_self(self);
    if (!rt_val_is_tuple(e->args)) return rt_val_to_str(e->args);
    const rt_tuple *t = rt_val_tuple_ptr(e->args);
    if (t->len == 0) return (rt_str){ "", 0 };
    if (t->len == 1) return rt_class_is_subclass(rt_val_obj_ptr(self)->cls, &rt_exc_KeyError) ? rt_val_repr(t->items[0]) : rt_val_to_str(t->items[0]);
    return rt_val_to_str(e->args);
}

static rt_str exc_repr(rt_val self)
{
    struct rt_exc *e = exc_self(self);
    size_t mark = g_sb.len;
    sb_puts(rt_val_obj_ptr(self)->cls->name);
    sb_putc('(');
    if (rt_val_is_tuple(e->args)) {
        const rt_tuple *t = rt_val_tuple_ptr(e->args);
        for (int64_t i = 0; i < t->len; i++) {
            if (i) sb_puts(", ");
            rt_str r = rt_val_repr(t->items[i]);
            sb_put(r.p, (size_t)r.len);
        }
    }
    sb_putc(')');
    return sb_take(mark);
}

static rt_val exc_str_fn(rt_val *a, int64_t n) { if (n != 1) rt_fail_fmt("TypeError", "expected 0 arguments, got %lld", (long long)n - 1); return rt_val_str(exc_str(a[0])); }
static rt_val exc_repr_fn(rt_val *a, int64_t n) { if (n != 1) rt_fail_fmt("TypeError", "expected 0 arguments, got %lld", (long long)n - 1); return rt_val_str(exc_repr(a[0])); }
static rt_val exc_tb_get_fn(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "expected 0 arguments, got %lld", (long long)n - 1);
    return exc_tb_get_impl(exc_self(a[0]));
}
static rt_val exc_tb_set_fn(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "expected 1 argument, got %lld", (long long)n - 1);
    exc_tb_set_val(exc_self(a[0]), a[1]);
    return rt_val_none();
}
static rt_val exc_with_tb_fn(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "BaseException.with_traceback() takes exactly one argument (%lld given)", (long long)(n - 1));
    exc_tb_set_val(exc_self(a[0]), a[1]);
    return a[0];
}

/* OSError.__init__: builds the instance only for a subclass with its own __init__ (see ose_use_init); otherwise __new__ did it all */
static rt_val oserror_init_fn(rt_val *a, int64_t n)
{
    if (n < 1) rt_fail("TypeError", "descriptor '__init__' of 'OSError' object needs an argument");
    (void)exc_self(a[0]);
    if (ose_use_init(rt_val_obj_ptr(a[0])->cls)) ose_fill(a[0], n - 1, a + 1);
    return rt_val_none();
}

static rt_str oserror_str(rt_val self)
{
    (void)exc_self(self);
    if (!ose_has(self, OSE_PAIR)) return exc_str(self);
    rt_str en = rt_val_to_str(ose_get(self, OSE_ERRNO));
    rt_str se = rt_val_to_str(ose_get(self, OSE_STRERROR));
    rt_val fn = ose_get(self, OSE_FILENAME), fn2 = ose_get(self, OSE_FILENAME2);
    rt_str fr = { "", 0 }, f2 = { "", 0 };
    if (!rt_val_is_none(fn)) {
        fr = rt_val_repr(fn);
        if (!rt_val_is_none(fn2)) f2 = rt_val_repr(fn2);
    }
    size_t mark = g_sb.len;
    sb_puts("[Errno ");
    sb_put(en.p, (size_t)en.len);
    sb_puts("] ");
    sb_put(se.p, (size_t)se.len);
    if (!rt_val_is_none(fn)) {
        sb_puts(": ");
        sb_put(fr.p, (size_t)fr.len);
        if (!rt_val_is_none(fn2)) {
            sb_puts(" -> ");
            sb_put(f2.p, (size_t)f2.len);
        }
    }
    return sb_take(mark);
}

static rt_val oserror_str_fn(rt_val *a, int64_t n) { if (n != 1) rt_fail_fmt("TypeError", "expected 0 arguments, got %lld", (long long)n - 1); return rt_val_str(oserror_str(a[0])); }

static rt_slot oserr_slots[] = { RT_SLOT("__init__"), RT_SLOT("__str__") };

bool rt_exc_inited;

void rt_exc_init(void)
{
    if (rt_exc_inited) return;
    rt_exc_inited = true;
    rt_throw_hook = rt_throw;
    rt_gc_add_root(ose_names, sizeof ose_names);
    rt_gc_add_root(oserr_slots, sizeof oserr_slots);
    static rt_val (*const ofns[])(rt_val *, int64_t) = { oserror_init_fn, oserror_str_fn };
    static const char *const onames[] = { "__init__", "__str__" };
    static const char *const oquals[] = { "OSError.__init__", "OSError.__str__" };
    for (int i = 0; i < 2; i++) {
        oserr_slots[i].id = rt_name_c(onames[i]);
        oserr_slots[i].fn = rt_val_func(rt_func_new(ofns[i], oquals[i], -1, 0, NULL));
        oserr_slots[i].set = 1;
    }
    rt_exc_OSError.slots = oserr_slots;
    rt_exc_OSError.nslots = 2;
    static rt_val (*const fns[])(rt_val *, int64_t) = { exc_init_fn, exc_str_fn, exc_repr_fn, exc_with_tb_fn };
    static const char *const names[] = { "__init__", "__str__", "__repr__", "with_traceback" };
    static const char *const quals[] = { "BaseException.__init__", "BaseException.__str__", "BaseException.__repr__", "BaseException.with_traceback" };
    for (int i = 0; i < 4; i++) {
        rt_slot *s = rt_class_slot(&rt_exc_BaseException, rt_name_c(names[i]));
        s->fn = rt_val_func(rt_func_new(fns[i], quals[i], -1, 0, NULL));
        s->set = 1;
    }
    rt_val tb_prop = rt_property_new(
        rt_val_func(rt_func_new(exc_tb_get_fn, "BaseException.__traceback__", -1, 0, NULL)),
        rt_val_func(rt_func_new(exc_tb_set_fn, "BaseException.__traceback__", -1, 0, NULL)),
        rt_val_none(), rt_val_none());
    ntab_put((ntab **)&rt_exc_BaseException.extra, rt_name_c("__traceback__"), tb_prop);
    rt_gc_register_class(&rt_exc_BaseException);
    rt_gc_class_wb(&rt_exc_BaseException);
    rt_val tbn_prop = rt_property_new(
        rt_val_func(rt_func_new(tb_next_get, "traceback.tb_next", -1, 0, NULL)),
        rt_val_func(rt_func_new(tb_next_set, "traceback.tb_next", -1, 0, NULL)),
        rt_val_none(), rt_val_none());
    ntab_put((ntab **)&rt_type_traceback.extra, rt_name_c("tb_next"), tbn_prop);
    rt_gc_register_class(&rt_type_traceback);
    rt_gc_class_wb(&rt_type_traceback);
    rt_mro_cache_invalidate();
}

/* ---------- frames, throwing, catching ---------- */

void rt_try_push(rt_try *t)
{
    rt_thread_state *ts = rt_tls_get();
    t->prev = ts->try_top;
    t->depth = ts->depth;
    t->nest = ts->nest;
    t->unpack = ts->unpack_mode;
    t->repr = ts->repr_len;
    t->locks = ts->held_locks_n;
    t->mod_frame = ts->mod_frame_top;
    t->sb = ts->sb.len;
    t->handled = ts->handled;
    ts->try_top = t;
    if (!rt_exc_inited) rt_exc_init();
}

rt_val rt_try_caught(rt_try *t)
{
    rt_thread_state *ts = rt_tls_get();
    rt_locks_unwind_to(t->locks);
    ts->depth = t->depth;
    ts->nest = t->nest;
    ts->unpack_mode = t->unpack;
    ts->repr_len = t->repr;
    ts->mod_frame_top = t->mod_frame;
    ts->sb.len = t->sb;
    ts->handled = t->handled;
    return ts->cur_exc;
}

static _Noreturn void uncaught(rt_val exc);

static _Noreturn void raise_obj(rt_val exc, bool set_context)
{
    struct rt_exc *e = (struct rt_exc *)rt_val_obj_ptr(exc);
    rt_val active = rt_active_exc();
    if (set_context && rt_val_is_obj(active) && rt_val_obj_ptr(active) != rt_val_obj_ptr(exc)) {
        e->context = active;
        rt_gc_wb_val(&e->context, active);
    }
    if (rt_val_is_none(e->tb)) e->tb = RT_EXC_TB_LAZY;
    if (!rt_try_top) uncaught(exc);
    rt_try *t = rt_try_top;
    rt_try_top = t->prev;
    rt_cur_exc = exc;
    RT_LONGJMP(t->jb, 1);
}

void rt_throw(const char *name, const char *msg, int64_t len)
{
    if (!rt_exc_inited) rt_exc_init();
    rt_thread_state *ts = rt_tls_get();
    ts->aug_on = false;
    if (rt_fail_hook) rt_fail_hook(name, msg);
    rt_class *c = exc_by_name(name);
    if (c == &rt_exc_MemoryError) {
        if (ts->in_memory_error) { out_flush(); fputs("MemoryError\n", stderr); fflush(stderr); exit(1); }
        ts->in_memory_error = 1;
    }
    rt_val arg;
    int64_t n = 0;
    if (len > 0) { arg = rt_val_str(make_str(msg, (size_t)len)); n = 1; }
    rt_val e = rt_exc_make(c, n, &arg);
    if (strcmp(name, "AttributeError") == 0) sg_note(e, msg);
    ts->in_memory_error = 0;
    raise_obj(e, true);
}

void rt_fail_key(rt_val key)
{
    if (!rt_exc_inited) rt_exc_init();
    if (rt_fail_hook) { rt_str r = rt_val_repr(key); char *b = arena_alloc((size_t)r.len + 1); memcpy(b, r.p, (size_t)r.len); b[r.len] = 0; rt_fail_hook("KeyError", b); }
    raise_obj(rt_exc_make(&rt_exc_KeyError, 1, &key), true);
}

static rt_val exc_normalize(rt_val x, const char *what)
{
    if (rt_val_is_class(x)) {
        class_ready(rt_val_class_ptr(x));
        if (rt_val_class_ptr(x)->is_exc) {
            rt_val e = class_construct(rt_val_class_ptr(x), NULL, 0);
            if (rt_val_is_obj(e) && rt_class_is_subclass(rt_val_obj_ptr(e)->cls, &rt_exc_BaseException)) return e;
            rt_fail_fmt("TypeError", "calling %s should have returned an instance of BaseException, not %s", rt_val_class_ptr(x)->name, tag_name(e));
        }
    } else if (rt_val_is_obj(x) && rt_class_is_subclass(rt_val_obj_ptr(x)->cls, &rt_exc_BaseException)) {
        return x;
    }
    rt_fail("TypeError", what);
}

void rt_raise_val(rt_val x) { if (!rt_exc_inited) rt_exc_init(); raise_obj(exc_normalize(x, "exceptions must derive from BaseException"), true); }

void rt_raise_from(rt_val x, rt_val cause)
{
    if (!rt_exc_inited) rt_exc_init();
    rt_val e = exc_normalize(x, "exceptions must derive from BaseException");
    struct rt_exc *s = (struct rt_exc *)rt_val_obj_ptr(e);
    if (rt_val_is_none(cause)) s->cause = cause;
    else s->cause = exc_normalize(cause, "exception causes must derive from BaseException");
    rt_gc_wb_val(&s->cause, s->cause);
    s->suppress = rt_val_bool(true);
    raise_obj(e, true);
}

void rt_reraise(void)
{
    if (!rt_exc_inited) rt_exc_init();
    rt_val active = rt_active_exc();
    if (!rt_val_is_obj(active)) rt_fail("RuntimeError", "No active exception to reraise");
    raise_obj(active, false);
}

void rt_raise_again(rt_val exc) { if (!rt_exc_inited) rt_exc_init(); raise_obj(exc, false); }

rt_bool rt_exc_match(rt_val exc, rt_class *c) { return rt_val_is_obj(exc) && rt_class_is_subclass(rt_val_obj_ptr(exc)->cls, c); }

rt_bool rt_exc_match_val(rt_val exc, rt_val spec)
{
    if (!rt_exc_inited) rt_exc_init();
    if (rt_val_is_pyobj(spec) && rt_pybridge_ops) return rt_pybridge_ops->exc_match(exc, spec);
    if (rt_val_is_class(spec)) {
        class_ready(rt_val_class_ptr(spec));
        if (!rt_val_class_ptr(spec)->is_exc) rt_fail("TypeError", "catching classes that do not inherit from BaseException is not allowed");
        return rt_exc_match(exc, rt_val_class_ptr(spec));
    }
    if (rt_val_is_tuple(spec)) {
        for (int64_t i = 0; i < rt_val_tuple_ptr(spec)->len; i++) if (rt_exc_match_val(exc, rt_val_tuple_ptr(spec)->items[i])) return true;
        return false;
    }
    rt_fail("TypeError", "catching classes that do not inherit from BaseException is not allowed");
}

rt_bool rt_val_isinstance_val(rt_val v, rt_val spec)
{
    if (!rt_exc_inited) rt_exc_init();
    if (rt_val_is_tuple(spec)) {
        for (int64_t i = 0; i < rt_val_tuple_ptr(spec)->len; i++) if (rt_val_isinstance_val(v, rt_val_tuple_ptr(spec)->items[i])) return true;
        return false;
    }
    if ((rt_val_is_pyobj(v) || rt_val_is_pyobj(spec)) && rt_pybridge_ops) return rt_pybridge_ops->isinstance(v, spec);
    if (rt_val_is_class(spec)) return rt_val_is_obj(v) && rt_class_is_subclass(rt_val_obj_ptr(v)->cls, rt_val_class_ptr(spec));
    rt_fail("TypeError", "isinstance() arg 2 must be a type, a tuple of types, or a union");
}

/* ---------- uncaught: CPython's last traceback line, exit code 1 (SystemExit: its code) ---------- */

static _Noreturn void uncaught(rt_val exc)
{
    rt_thread_state *ts = rt_tls_get();
    rt_class *c = rt_val_obj_ptr(exc)->cls;
    if (rt_io_flush_std_hook) rt_io_flush_std_hook();
    out_flush();
    if (rt_class_is_subclass(c, &rt_exc_SystemExit)) {
        const rt_val args = ((struct rt_exc *)rt_val_obj_ptr(exc))->args;
        int code = 0;
        if (rt_val_is_tuple(args) && rt_val_tuple_ptr(args)->len == 1) {
            rt_val a = rt_val_tuple_ptr(args)->items[0];
            if (rt_val_is_int(a) || rt_val_is_bool(a)) code = (int)(rt_val_i48(a) & 0xff);
            else if (!rt_val_is_none(a)) { rt_str s = rt_val_to_str(a); fprintf(stderr, "%.*s\n", (int)s.len, s.p); code = 1; }
        } else if (rt_val_is_tuple(args) && rt_val_tuple_ptr(args)->len > 1) {
            rt_str s = rt_val_to_str(args);
            fprintf(stderr, "%.*s\n", (int)s.len, s.p);
            code = 1;
        }
        fflush(stderr);
        exit(code);
    }
    if (ts->uncaught_busy) { fprintf(stderr, "%s\n", c->name); fflush(stderr); exit(1); }
    ts->uncaught_busy = 1;
    rt_str s = rt_val_to_str(exc);
    out_flush();
    char sugg[256];
    if (s.len) fprintf(stderr, "%s: %.*s%s\n", c->name, (int)s.len, s.p, sg_suffix(exc, sugg, sizeof sugg));
    else fprintf(stderr, "%s\n", c->name);
    fflush(stderr);
    exit(1);
}
