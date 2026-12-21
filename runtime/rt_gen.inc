/* canopy runtime, F9: generator objects (docs/DESIGN.md "Generators"). Included by rt.c after rt_core_itertools.inc.
 *
 * A generator function is compiled to two C functions: the factory (the function the program calls: it allocates the heap frame, a `struct
 * gf_N` whose first member is the rt_gen below, and returns the generator object) and the resume function, which holds the body and jumps
 * to the point where the frame was suspended (a `switch` on rt_gen.pc whose case labels are inside the body: plain C11). The local
 * variables of the function live in the frame, so a yield only stores pc and returns. A generator is an instance of the native class
 * `generator`, so `for`, list(), sum(), zip() and every other consumer drive it through __iter__ / __next__ (rt_obj_iter).
 *
 * state: CREATED -> SUSPENDED <-> RUNNING -> DONE. An exception that leaves the body, a return and close() end it. The exception state
 * (`rt_handled`, what a bare `raise` re-raises) belongs to the generator while it runs, as CPython's gi_exc_state does. */

#define GEN_CREATED 0
#define GEN_SUSPENDED 1
#define GEN_RUNNING 2
#define GEN_DONE 3

static const rt_name *gen_value_name(void)
{
    static const rt_name *n;
    if (!n) n = rt_name_c("value");
    return n;
}

/* StopIteration(value): the value is `args[0]` and the attribute `.value` */
static rt_val gen_stop_exc(rt_val value)
{
    rt_val args[1];
    args[0] = value;
    rt_val e = rt_exc_make(&rt_exc_StopIteration, rt_val_is_none(value) ? 0 : 1, args);
    rt_obj_extra_put(rt_val_obj_ptr(e), gen_value_name(), value);
    return e;
}

static _Noreturn void gen_raise_stop(rt_val value) { rt_raise_val(gen_stop_exc(value)); }

/* the value a StopIteration carries: .value, else args[0], else None */
static rt_val gen_stop_value(rt_val exc)
{
    rt_val v;
    if (rt_obj_extra_get(rt_val_obj_ptr(exc), gen_value_name(), &v)) return v;
    rt_val args = ((struct rt_exc *)rt_val_obj_ptr(exc))->args;
    if (rt_val_is_tuple(args) && rt_val_tuple_ptr(args)->len > 0) return rt_val_tuple_ptr(args)->items[0];
    return rt_val_none();
}

static bool gen_is(const rt_class *c) { return c == &rt_gen_class || c == &rt_coro_class || c == &rt_agen_class; }

/* what the messages call the object: generator, coroutine, async generator */
static const char *gen_kind(const rt_gen *g)
{
    return g->base.cls == &rt_coro_class ? "coroutine" : g->base.cls == &rt_agen_class ? "async generator" : "generator";
}

static rt_gen *gen_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !gen_is(rt_val_obj_ptr(a[0])->cls)) {
        rt_fail_fmt("TypeError", "descriptor '%s' for 'generator' objects doesn't apply to a '%s' object", meth, n < 1 ? "?" : tag_name(a[0]));
    }
    return (rt_gen *)rt_val_obj_ptr(a[0]);
}

void rt_gen_init(rt_gen *g, int (*resume)(rt_gen *, int, rt_val, rt_val *), const char *name)
{
    rt_gen_init_props();
    g->resume = resume;
    g->pc = 0;
    g->state = GEN_CREATED;
    g->handled = rt_val_none();
    g->name = name;
    g->ag_hooks_inited = 0;
    g->ag_finalizer = rt_val_none();
    g->waiting = rt_val_none();
    g->frame_obj = rt_val_none();
    g->code_obj = rt_val_none();
    g->name_val = rt_val_none();
    g->qual_val = rt_val_none();
}

/* Raised at the point where a suspended generator resumes: throw(exc) raises exc there, close() raises GeneratorExit there. */
void rt_gen_resume_check(int mode, rt_val sent)
{
    if (mode == RT_GEN_THROW) rt_raise_val(sent);
    if (mode == RT_GEN_CLOSE) rt_raise_val(rt_val_class(&rt_exc_GeneratorExit));
}

/* Run the body until the next yield (true: *out is the yielded value) or until it ends (false: *out is the return value, None for none). */
static bool gen_run(rt_gen *g, int mode, rt_val sent, rt_val *out)
{
    rt_thread_state *ts = rt_tls_get();
    rt_exc_link link = { ts->handled, ts->exc_chain };
    ts->exc_chain = &link;
    ts->handled = g->handled;
    g->state = GEN_RUNNING;
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        int y = g->resume(g, mode, sent, out);
        rt_try_pop(&t);
        g->handled = ts->handled;
        rt_gc_wb_val(&g->handled, g->handled);
        ts->handled = link.handled;
        ts->exc_chain = link.prev;
        g->state = y ? GEN_SUSPENDED : GEN_DONE;
        if (!y) { g->waiting = rt_val_none(); g->frame_obj = rt_val_none(); }
        return y != 0;
    }
    rt_val exc = rt_try_caught(&t);
    g->state = GEN_DONE;
    g->handled = rt_val_none();
    g->waiting = rt_val_none();
    g->frame_obj = rt_val_none();
    ts->handled = link.handled;
    ts->exc_chain = link.prev;
    if (rt_exc_match(exc, &rt_exc_StopIteration)) {
        /* PEP 479: a StopIteration that leaves the body is a RuntimeError caused by it */
        rt_val args[1];
        args[0] = rt_val_str(g->base.cls == &rt_coro_class ? RT_STR("coroutine raised StopIteration")
                             : g->base.cls == &rt_agen_class ? RT_STR("async generator raised StopIteration") : RT_STR("generator raised StopIteration"));
        rt_val re = rt_exc_make(&rt_exc_RuntimeError, 1, args);
        rt_raise_from(re, exc);
    }
    rt_raise_again(exc);
}

/* One step with the state rules of CPython's gen_send_ex. Exhausted: (false, None). */
static bool gen_step(rt_gen *g, int mode, rt_val sent, rt_val *out)
{
    *out = rt_val_none();
    if (g->state == GEN_RUNNING) rt_fail_fmt("ValueError", "%s already executing", gen_kind(g));
    if (g->state == GEN_DONE) {
        if (mode == RT_GEN_THROW) rt_raise_val(sent);
        return false;
    }
    if (g->state == GEN_CREATED) {
        if (mode == RT_GEN_SEND && !rt_val_is_none(sent)) rt_fail_fmt("TypeError", "can't send non-None value to a just-started %s", gen_kind(g));
        if (mode != RT_GEN_SEND) {
            g->state = GEN_DONE;
            if (mode == RT_GEN_THROW) rt_raise_val(sent);
            return false;
        }
    }
    return gen_run(g, mode, sent, out);
}

/* close(): GeneratorExit at the suspension point; a body that yields again is a RuntimeError */
static void gen_close_impl(rt_gen *g)
{
    rt_val out;
    if (g->state == GEN_CREATED) {
        g->state = GEN_DONE;
        g->waiting = rt_val_none();
        g->frame_obj = rt_val_none();
        return;
    }
    if (g->state == GEN_DONE) return;
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        bool y = gen_step(g, RT_GEN_CLOSE, rt_val_none(), &out);
        rt_try_pop(&t);
        if (y) rt_fail_fmt("RuntimeError", "%s ignored GeneratorExit", gen_kind(g));
        return;
    }
    rt_val exc = rt_try_caught(&t);
    if (rt_exc_match(exc, &rt_exc_GeneratorExit) || rt_exc_match(exc, &rt_exc_StopIteration)) return;
    rt_raise_again(exc);
}

static rt_val gen_next_slot(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "__next__");
    rt_val out;
    if (gen_step(g, RT_GEN_SEND, rt_val_none(), &out)) return out;
    gen_raise_stop(out);
}

static rt_val gen_send_slot(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "send");
    if (n != 2) rt_fail_fmt("TypeError", "generator.send() takes exactly one argument (%d given)", (int)(n - 1));
    rt_val out;
    if (gen_step(g, RT_GEN_SEND, a[1], &out)) return out;
    gen_raise_stop(out);
}

static rt_val gen_throw_exc(rt_val *a, int64_t n)
{
    rt_val e = a[1];
    if (rt_val_is_class(e)) {
        rt_val args[1];
        int64_t k = 0;
        if (n >= 3 && !rt_val_is_none(a[2])) {
            if (rt_val_is_tuple(a[2])) return rt_val_call(e, rt_val_tuple_ptr(a[2])->items, rt_val_tuple_ptr(a[2])->len);
            args[k++] = a[2];
        }
        return rt_val_call(e, args, k);
    }
    if (n >= 3 && !rt_val_is_none(a[2]) && !rt_val_is_obj(a[2])) rt_fail("TypeError", "instance exception may not have a separate value");
    return e;
}

static rt_val gen_throw_slot(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "throw");
    if (n < 2 || n > 4) rt_fail_fmt("TypeError", "throw expected at most 3 arguments, got %d", (int)(n - 1));
    rt_val e = gen_throw_exc(a, n);
    if (!rt_val_is_obj(e) || !rt_class_is_subclass(rt_val_obj_ptr(e)->cls, &rt_exc_BaseException)) {
        rt_fail("TypeError", "exceptions must be classes or instances deriving from BaseException, not object");
    }
    rt_val out;
    if (gen_step(g, RT_GEN_THROW, e, &out)) return out;
    gen_raise_stop(out);
}

static rt_val gen_close_slot(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "close");
    gen_close_impl(g);
    return rt_val_none();
}

static rt_val gen_iter_slot(rt_val *a, int64_t n)
{
    if (n != 1 || !rt_val_is_obj(a[0])) rt_fail("TypeError", "__iter__() takes no arguments");
    return a[0];
}

static rt_val gen_repr_slot(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "__repr__");
    char buf[64];
    snprintf(buf, sizeof buf, " at %p>", (void *)g);
    size_t mark = g_sb.len;
    sb_puts("<");
    sb_puts(g->base.cls->name);
    sb_puts(" object ");
    sb_puts(g->name);
    sb_puts(buf);
    return rt_val_str(sb_take(mark));
}

/* `yield from`: one step of the delegation. `it` is the delegate (an iterator the generated code keeps in the frame), mode / sent say how
 * the outer generator was resumed. true: the delegate produced *out, which the outer generator yields. false: the delegate is finished and
 * *out is its return value (the value of the `yield from` expression). close() closes the delegate and then raises GeneratorExit here;
 * throw() goes to the delegate's throw, or is raised here when it has none; send() of a non-None value goes to the delegate's send. */
static bool gen_call_stop(rt_val recv, const char *meth, rt_val *args, int64_t n, rt_val *out)
{
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        rt_val r = rt_obj_call_method(recv, rt_name_c(meth), args, n);
        rt_try_pop(&t);
        *out = r;
        return true;
    }
    rt_val exc = rt_try_caught(&t);
    if (rt_exc_match(exc, &rt_exc_StopIteration)) {
        *out = gen_stop_value(exc);
        return false;
    }
    rt_raise_again(exc);
}

bool rt_gen_yield_from(rt_iter *it, int mode, rt_val sent, rt_val *out)
{
    *out = rt_val_none();
    bool is_obj = it->kind == RT_IT_OBJ;
    rt_gen *g = (is_obj && gen_is(it->u.o->cls)) ? (rt_gen *)it->u.o : NULL;
    rt_val recv = is_obj ? rt_val_obj(it->u.o) : rt_val_none();
    if (mode == RT_GEN_CLOSE) {
        if (g) {
            gen_close_impl(g);
        } else if (is_obj) {
            rt_val f;
            if (attr_lookup(recv, rt_name_c("close"), &f)) rt_val_call(f, NULL, 0);
        }
        rt_raise_val(rt_val_class(&rt_exc_GeneratorExit));
    }
    if (mode == RT_GEN_THROW) {
        if (g) return gen_step(g, RT_GEN_THROW, sent, out);
        rt_val f;
        if (is_obj && attr_lookup(recv, rt_name_c("throw"), &f)) return gen_call_stop(recv, "throw", &sent, 1, out);
        rt_raise_val(sent);
    }
    if (g) return gen_step(g, RT_GEN_SEND, sent, out);
    if (is_obj) {
        if (rt_val_is_none(sent)) return gen_call_stop(recv, "__next__", NULL, 0, out);
        return gen_call_stop(recv, "send", &sent, 1, out);
    }
    if (!rt_val_is_none(sent)) rt_fail_fmt("AttributeError", "'%s' object has no attribute 'send'", "iterator");
    return rt_iter_next(it, out) != 0;
}

/* ---------- iter() and next() ---------- */

/* iter(x) of a value that is not an iterator itself: an object that holds the rt_iter. The class name is CPython's (list_iterator, ...). */
typedef struct rt_iterwrap {
    rt_obj base;
    rt_iter it;
    rt_val callable, sentinel;   /* iter(callable, sentinel) */
    int mode;                    /* 0 plain, 1 callable / sentinel, 2 finished */
} rt_iterwrap;

static rt_class iw_cls_list, iw_cls_tuple, iw_cls_str, iw_cls_dict, iw_cls_set, iw_cls_range, iw_cls_generic, iw_cls_call;
static rt_class iw_cls_enum, iw_cls_zip, iw_cls_rev, iw_cls_longrange;

static bool iw_is(const rt_class *c)
{
    return c == &iw_cls_list || c == &iw_cls_tuple || c == &iw_cls_str || c == &iw_cls_dict || c == &iw_cls_set || c == &iw_cls_range ||
           c == &iw_cls_generic || c == &iw_cls_call || c == &iw_cls_enum || c == &iw_cls_zip || c == &iw_cls_rev || c == &iw_cls_longrange;
}

static rt_iterwrap *iw_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !iw_is(rt_val_obj_ptr(a[0])->cls)) {
        rt_fail_fmt("TypeError", "descriptor '%s' requires an iterator object", meth);
    }
    return (rt_iterwrap *)rt_val_obj_ptr(a[0]);
}

static rt_val iw_next(rt_val *a, int64_t n)
{
    rt_iterwrap *w = iw_self(a, n, "__next__");
    rt_val out;
    if (w->mode == 2) gen_raise_stop(rt_val_none());
    if (w->mode == 1) {
        rt_val r = rt_val_call(w->callable, NULL, 0);
        if (rt_val_eq(r, w->sentinel)) {
            w->mode = 2;
            gen_raise_stop(rt_val_none());
        }
        return r;
    }
    if (rt_iter_next(&w->it, &out)) return out;
    w->mode = 2;
    gen_raise_stop(rt_val_none());
}

static rt_val iw_repr(rt_val *a, int64_t n)
{
    rt_iterwrap *w = iw_self(a, n, "__repr__");
    char buf[64];
    snprintf(buf, sizeof buf, " object at %p>", (void *)w);
    size_t mark = g_sb.len;
    sb_putc('<');
    sb_puts(w->base.cls->name);
    sb_puts(buf);
    return rt_val_str(sb_take(mark));
}

static rt_func iwf_next = { .fn = iw_next, .name = "iterator.__next__", .nparams = -1 };
static rt_func iwf_iter = { .fn = gen_iter_slot, .name = "iterator.__iter__", .nparams = -1 };
static rt_func iwf_repr = { .fn = iw_repr, .name = "iterator.__repr__", .nparams = -1 };
#define IW_SLOTS(var) static rt_slot var[] = { RT_SLOT_FN("__iter__", iwf_iter), \
    RT_SLOT_FN("__next__", iwf_next), RT_SLOT_FN("__repr__", iwf_repr) }
IW_SLOTS(iw_slots_list); IW_SLOTS(iw_slots_tuple); IW_SLOTS(iw_slots_str); IW_SLOTS(iw_slots_dict); IW_SLOTS(iw_slots_set);
IW_SLOTS(iw_slots_range); IW_SLOTS(iw_slots_generic); IW_SLOTS(iw_slots_call);
IW_SLOTS(iw_slots_enum); IW_SLOTS(iw_slots_zip); IW_SLOTS(iw_slots_rev);
#define IW_CLASS(var, sl, label) var = (rt_class){ .name = label, .slots = sl, .nslots = 3, .size = sizeof(rt_iterwrap) }

static void iw_init(void)
{
    static bool done;
    if (done) return;
    done = true;
    IW_CLASS(iw_cls_list, iw_slots_list, "list_iterator");
    IW_CLASS(iw_cls_tuple, iw_slots_tuple, "tuple_iterator");
    IW_CLASS(iw_cls_str, iw_slots_str, "str_ascii_iterator");
    IW_CLASS(iw_cls_dict, iw_slots_dict, "dict_keyiterator");
    IW_CLASS(iw_cls_set, iw_slots_set, "set_iterator");
    IW_CLASS(iw_cls_range, iw_slots_range, "range_iterator");
    IW_CLASS(iw_cls_longrange, iw_slots_range, "longrange_iterator");
    IW_CLASS(iw_cls_generic, iw_slots_generic, "iterator");
    IW_CLASS(iw_cls_call, iw_slots_call, "callable_iterator");
    IW_CLASS(iw_cls_enum, iw_slots_enum, "enumerate");
    IW_CLASS(iw_cls_zip, iw_slots_zip, "zip");
    IW_CLASS(iw_cls_rev, iw_slots_rev, "reversed");
}

/* iter(x): x.__iter__() of an object (it must return an iterator), an iterator object for a built-in container */
rt_val rt_iter_builtin(rt_val x, int has_sentinel, rt_val sentinel)
{
    iw_init();
    if (has_sentinel) {
        rt_val f;
        if (!rt_val_is_func(x) && !rt_val_is_bound(x) && !rt_val_is_class(x) && !rt_val_is_pyobj(x) && !(rt_val_is_obj(x) && attr_lookup(x, rt_name_c("__call__"), &f))) rt_fail("TypeError", "iter(v, w): v must be callable");
        rt_iterwrap *w = (rt_iterwrap *)rt_obj_new(&iw_cls_call, sizeof(rt_iterwrap));
        w->callable = x;
        w->sentinel = sentinel;
        w->mode = 1;
        return rt_val_obj(&w->base);
    }
    if (rt_val_is_obj(x) || rt_val_is_class(x)) {
        if (rt_val_is_obj(x) && (rt_val_obj_ptr(x)->cls == &rt_gen_class || iw_is(rt_val_obj_ptr(x)->cls))) return x;
        rt_iter it = rt_obj_iter(x);
        if (it.kind == RT_IT_OBJ) return rt_val_obj(it.u.o);
        rt_iterwrap *pw = (rt_iterwrap *)rt_obj_new(&iw_cls_generic, sizeof(rt_iterwrap));      /* an instance of a class deriving from list, dict ...: its own value's iterator */
        pw->it = it;
        return rt_val_obj(&pw->base);
    }
    rt_class *c = &iw_cls_generic;
    switch (rt_val_tag(x)) {
    case RT_T_LIST: c = &iw_cls_list; break;
    case RT_T_TUPLE: c = &iw_cls_tuple; break;
    case RT_T_STR: c = &iw_cls_str; break;
    case RT_T_DICT: c = &iw_cls_dict; break;
    case RT_T_SET: c = &iw_cls_set; break;
    case RT_T_RANGE: c = rt_val_range_ptr(x)->big ? &iw_cls_longrange : &iw_cls_range; break;
    default: break;
    }
    rt_iter it = rt_val_iter(x);
    rt_iterwrap *w = (rt_iterwrap *)rt_obj_new(c, sizeof(rt_iterwrap));
    w->it = it;
    return rt_val_obj(&w->base);
}

/* enumerate(...) / zip(...) / reversed(...) used as a value: the rt_iter the compiler built, in an object (kind 0 enumerate, 1 zip, 2 reversed) */
rt_val rt_iter_wrap(rt_iter it, int kind)
{
    iw_init();
    rt_iterwrap *w = (rt_iterwrap *)rt_obj_new(kind == 0 ? &iw_cls_enum : kind == 1 ? &iw_cls_zip : &iw_cls_rev, sizeof(rt_iterwrap));
    w->it = it;
    return rt_val_obj(&w->base);
}

static rt_val rt_zip_call(rt_val *a, int64_t n)
{
    /* rt_sig: nparams=0, nkwonly=1 (strict), varargs=1 (*iterables) -> a[0]=strict, a[1]=iterables tuple */
    (void)n;
    rt_bool strict = (!rt_val_is_dummy(a[0])) ? rt_val_truthy(a[0]) : false;
    rt_tuple *its_t = rt_val_tuple_ptr(a[1]);
    rt_iter *subs = its_t->len > 0 ? (rt_iter *)rt_alloc((size_t)its_t->len * sizeof(rt_iter)) : NULL;
    for (int64_t i = 0; i < its_t->len; i++) subs[i] = rt_val_iter(its_t->items[i]);
    return rt_iter_wrap(rt_iter_zip(its_t->len, subs, strict), 1);
}

static const char *const rt_zip_pnames[] = { "strict" };
static const uint8_t rt_zip_kwhasdef[] = { 1 };
static const rt_sig rt_zip_sig = { .nposonly = 0, .nkwonly = 1, .varargs = 1, .varkw = 0, .kwhasdef = rt_zip_kwhasdef };
static rt_func rt_zip_fn = {
    .fn = rt_zip_call, .name = "zip", .nparams = 0, .ndefaults = 0, .defaults = NULL,
    .pnames = rt_zip_pnames, .has_env = RT_FUNC_NOBIND, .sig = &rt_zip_sig,
};

rt_val rt_zip_val(void) { return rt_val_func(&rt_zip_fn); }

/* the with statement: the parser's try/except/finally calls these three (docs/DESIGN.md "Generators", with) */
rt_val rt_with_enter(rt_val mgr)
{
    if (rt_val_is_pyobj(mgr) && rt_pybridge_ops) return rt_pybridge_ops->with_enter(mgr);
    if (rt_val_is_memview(mgr)) return mgr;
    static const rt_name *en, *xn;
    if (!en) { en = rt_name_c("__enter__"); xn = rt_name_c("__exit__"); }
    rt_val ef, xf;
    bool ebind = false, xbind = false;
    bool has_e = rt_val_is_obj(mgr) && obj_find(mgr, en, &ef, &ebind);
    bool has_x = rt_val_is_obj(mgr) && obj_find(mgr, xn, &xf, &xbind);
    if (!has_x) rt_fail_fmt("TypeError", "'%s' object does not support the context manager protocol (missed __exit__ method)", tag_name(mgr));
    if (!has_e) rt_fail_fmt("TypeError", "'%s' object does not support the context manager protocol (missed __enter__ method)", tag_name(mgr));
    if (!(rt_val_obj_ptr(mgr)->cls->ready & RT_CLS_HAS_GETATTRIBUTE) && rt_val_is_func(ef)) {
        if (ebind && !(rt_val_func_ptr(ef)->has_env & RT_FUNC_NOBIND)) return call_self(ef, mgr, NULL, 0);
        return rt_val_call(ef, NULL, 0);
    }
    return rt_obj_call_method(mgr, en, NULL, 0);
}

rt_bool rt_with_exit(rt_val mgr, rt_val exc)
{
    if (rt_val_is_pyobj(mgr) && rt_pybridge_ops) return rt_pybridge_ops->with_exit(mgr, exc);
    if (rt_val_is_memview(mgr)) {
        rt_bytes *mv = rt_val_bytes_ptr(mgr);
        if (mv->owner) { mv->owner->exports--; mv->owner = NULL; }
        return 0;
    }
    static const rt_name *xn;
    if (!xn) xn = rt_name_c("__exit__");
    rt_val a[3];
    a[0] = rt_val_type(exc);
    a[1] = exc;
    a[2] = rt_val_none();
    return rt_val_truthy(rt_obj_call_method(mgr, xn, a, 3));
}

rt_val rt_with_exit_none(rt_val mgr)
{
    if (rt_val_is_pyobj(mgr) && rt_pybridge_ops) return rt_pybridge_ops->with_exit_none(mgr);
    if (rt_val_is_memview(mgr)) {
        rt_bytes *mv = rt_val_bytes_ptr(mgr);
        if (mv->owner) { mv->owner->exports--; mv->owner = NULL; }
        return rt_val_none();
    }
    static const rt_name *xn;
    if (!xn) xn = rt_name_c("__exit__");
    rt_val a[3];
    a[0] = rt_val_none();
    a[1] = rt_val_none();
    a[2] = rt_val_none();
    (void)rt_obj_call_method(mgr, xn, a, 3);
    return rt_val_none();
}

/* next(it) / next(it, default) */
rt_val rt_next_builtin(rt_val it, int has_default, rt_val dflt)
{
    if (rt_val_is_pyobj(it) && rt_pybridge_ops) return rt_pybridge_ops->next_builtin(it, has_default, dflt);
    rt_val f;
    if (!rt_val_is_obj(it) || !mro_method(rt_val_obj_ptr(it)->cls, rt_wk(RT_WK_NEXT), &f)) {
        rt_fail_fmt("TypeError", "'%s' object is not an iterator", tag_name(it));
    }
    rt_val out;
    if (rt_val_obj_ptr(it)->cls == &rt_gen_class) {
        if (gen_step((rt_gen *)rt_val_obj_ptr(it), RT_GEN_SEND, rt_val_none(), &out)) return out;
        if (has_default) return dflt;
        gen_raise_stop(out);
    }
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        rt_val r = call_self(f, it, NULL, 0);
        rt_try_pop(&t);
        return r;
    }
    rt_val exc = rt_try_caught(&t);
    if (has_default && rt_exc_match(exc, &rt_exc_StopIteration)) return dflt;
    rt_raise_again(exc);
}

/* ---------- coroutines (async def) and async generators ---------- */

/* A coroutine is a generator frame of the class `coroutine`: no __iter__ / __next__, driven by send() / throw() / close() (by whatever event loop
 * the program has), awaited with `await`, which delegates to it as `yield from` does. An async generator is a frame of the class
 * `async_generator`: its `yield v` hands rt_agen_wrap(v) to the one that drives the frame, while an `await` passes the awaited object's own
 * suspensions through, so __anext__() / asend() / athrow() / aclose() return an awaitable (rt_aw) that runs the frame until the next wrapped value. */
typedef struct rt_aw {
    rt_obj base;
    rt_gen *g;
    int kind;       /* 0 __anext__ / asend, 1 athrow, 2 aclose */
    int started, done;
    rt_val arg;
} rt_aw;
typedef struct rt_agen_wrapped {
    rt_obj base;
    rt_val v;
} rt_agen_wrapped;
typedef struct rt_coro_wrap {
    rt_obj base;
    rt_gen *g;
} rt_coro_wrap;

static rt_class aw_class, agen_wrapped_class, coro_wrap_class;
static rt_class gen_frame_class = { .name = "frame", .size = sizeof(rt_obj) };

static rt_coro_wrap *cw_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || rt_val_obj_ptr(a[0])->cls != &coro_wrap_class)
        rt_fail_fmt("TypeError", "descriptor '%s' for 'coroutine_wrapper' objects doesn't apply to a '%s' object", meth, n < 1 ? "?" : tag_name(a[0]));
    return (rt_coro_wrap *)rt_val_obj_ptr(a[0]);
}

static rt_val cw_next_slot(rt_val *a, int64_t n)
{
    rt_coro_wrap *w = cw_self(a, n, "__next__");
    rt_val out;
    if (gen_step(w->g, RT_GEN_SEND, rt_val_none(), &out)) return out;
    gen_raise_stop(out);
}

static rt_val cw_send_slot(rt_val *a, int64_t n)
{
    rt_coro_wrap *w = cw_self(a, n, "send");
    if (n != 2) rt_fail_fmt("TypeError", "coroutine_wrapper.send() takes exactly one argument (%d given)", (int)(n - 1));
    rt_val out;
    if (gen_step(w->g, RT_GEN_SEND, a[1], &out)) return out;
    gen_raise_stop(out);
}

static rt_val cw_throw_slot(rt_val *a, int64_t n)
{
    rt_coro_wrap *w = cw_self(a, n, "throw");
    if (n < 2 || n > 4) rt_fail_fmt("TypeError", "throw expected at most 3 arguments, got %d", (int)(n - 1));
    rt_val e = gen_throw_exc(a, n);
    if (!rt_val_is_obj(e) || !rt_class_is_subclass(rt_val_obj_ptr(e)->cls, &rt_exc_BaseException)) {
        rt_fail("TypeError", "exceptions must be classes or instances deriving from BaseException, not object");
    }
    rt_val out;
    if (gen_step(w->g, RT_GEN_THROW, e, &out)) return out;
    gen_raise_stop(out);
}

static rt_val cw_close_slot(rt_val *a, int64_t n)
{
    rt_coro_wrap *w = cw_self(a, n, "close");
    gen_close_impl(w->g);
    return rt_val_none();
}

static rt_val coro_await_slot(rt_val *a, int64_t n)
{
    if (n != 1 || !rt_val_is_obj(a[0]) || rt_val_obj_ptr(a[0])->cls != &rt_coro_class)
        rt_fail("TypeError", "descriptor '__await__' requires a 'coroutine' object");
    rt_coro_wrap *w = (rt_coro_wrap *)rt_obj_new(&coro_wrap_class, sizeof(rt_coro_wrap));
    w->g = (rt_gen *)rt_val_obj_ptr(a[0]);
    return rt_val_obj(&w->base);
}

static const char *gen_short_name(const char *qual)
{
    if (!qual) return "?";
    const char *dot = strrchr(qual, '.');
    return dot ? dot + 1 : qual;
}

static rt_val gen_cstr(const char *s) { return rt_val_str(make_str(s, strlen(s))); }

static rt_val gen_prop_running(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "running");
    return rt_val_bool(g->state == GEN_RUNNING);
}

static rt_val gen_prop_suspended(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "suspended");
    return rt_val_bool(g->state == GEN_SUSPENDED);
}

static rt_val gen_prop_state(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "state");
    if (g->base.cls == &rt_coro_class) {
        switch (g->state) {
        case GEN_CREATED: return gen_cstr("CORO_CREATED");
        case GEN_RUNNING: return gen_cstr("CORO_RUNNING");
        case GEN_SUSPENDED: return gen_cstr("CORO_SUSPENDED");
        default: return gen_cstr("CORO_CLOSED");
        }
    }
    if (g->base.cls == &rt_agen_class) {
        switch (g->state) {
        case GEN_CREATED: return gen_cstr("AGEN_CREATED");
        case GEN_RUNNING: return gen_cstr("AGEN_RUNNING");
        case GEN_SUSPENDED: return gen_cstr("AGEN_SUSPENDED");
        default: return gen_cstr("AGEN_CLOSED");
        }
    }
    switch (g->state) {
    case GEN_CREATED: return gen_cstr("GEN_CREATED");
    case GEN_RUNNING: return gen_cstr("GEN_RUNNING");
    case GEN_SUSPENDED: return gen_cstr("GEN_SUSPENDED");
    default: return gen_cstr("GEN_CLOSED");
    }
}

static rt_val gen_prop_waiting(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "waiting");
    return g->state == GEN_DONE ? rt_val_none() : g->waiting;
}

static rt_val gen_prop_origin(rt_val *a, int64_t n)
{
    (void)gen_self(a, n, "cr_origin");
    return rt_val_none();
}

static rt_val gen_prop_code(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "code");
    if (!rt_val_is_none(g->code_obj)) return g->code_obj;
    rt_obj *co = rt_obj_new(&rt_type_code, sizeof(rt_obj));
    int64_t flags = (g->base.cls == &rt_agen_class ? 0x200 : g->base.cls == &rt_coro_class ? 0x80 : 0x20) | (g->iter_coro ? 0x100 : 0);
    rt_val empty_t = rt_val_tuple(rt_tuple_empty());
    rt_obj_extra_put(co, rt_name_c("co_name"), gen_cstr(gen_short_name(g->name)));
    rt_obj_extra_put(co, rt_name_c("co_qualname"), gen_cstr(g->name ? g->name : "?"));
    rt_obj_extra_put(co, rt_name_c("co_filename"), gen_cstr("<compiled>"));
    rt_obj_extra_put(co, rt_name_c("co_firstlineno"), rt_val_int(1));
    rt_obj_extra_put(co, rt_name_c("co_argcount"), rt_val_int(0));
    rt_obj_extra_put(co, rt_name_c("co_posonlyargcount"), rt_val_int(0));
    rt_obj_extra_put(co, rt_name_c("co_kwonlyargcount"), rt_val_int(0));
    rt_obj_extra_put(co, rt_name_c("co_nlocals"), rt_val_int(0));
    rt_obj_extra_put(co, rt_name_c("co_flags"), rt_val_int(flags));
    rt_obj_extra_put(co, rt_name_c("co_varnames"), empty_t);
    rt_obj_extra_put(co, rt_name_c("co_consts"), empty_t);
    rt_obj_extra_put(co, rt_name_c("co_names"), empty_t);
    rt_obj_extra_put(co, rt_name_c("co_freevars"), empty_t);
    rt_obj_extra_put(co, rt_name_c("co_cellvars"), empty_t);
    rt_obj_extra_put(co, rt_name_c("co_code"), rt_bytes_lit("", 0));
    g->code_obj = rt_val_obj(co);
    return g->code_obj;
}

static rt_val gen_prop_frame(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "frame");
    if (g->state == GEN_DONE) return rt_val_none();
    if (rt_val_is_none(g->frame_obj)) {
        rt_class_init(&gen_frame_class);
        rt_obj *fr = rt_obj_new(&gen_frame_class, sizeof(rt_obj));
        rt_val co = gen_prop_code(a, n);
        rt_obj_extra_put(fr, rt_name_c("f_code"), co);
        rt_obj_extra_put(fr, rt_name_c("f_lineno"), rt_val_int(1));
        rt_obj_extra_put(fr, rt_name_c("f_back"), rt_val_none());
        rt_obj_extra_put(fr, rt_name_c("f_locals"), rt_val_dict(rt_dict_new()));
        rt_obj_extra_put(fr, rt_name_c("f_globals"), rt_val_dict(rt_globals_dict()));
        g->frame_obj = rt_val_obj(fr);
    }
    rt_obj_extra_put(rt_val_obj_ptr(g->frame_obj), rt_name_c("f_lasti"), rt_val_int(g->state == GEN_CREATED ? -1 : g->pc));
    return g->frame_obj;
}

static rt_val gen_prop_name_get(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "__name__");
    if (!rt_val_is_none(g->name_val)) return g->name_val;
    return gen_cstr(gen_short_name(g->name));
}

static rt_val gen_prop_name_set(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "__name__");
    if (n != 2 || !rt_val_is_str(a[1])) rt_fail("TypeError", "__name__ must be set to a string object");
    g->name_val = a[1];
    return rt_val_none();
}

static rt_val gen_prop_qual_get(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "__qualname__");
    if (!rt_val_is_none(g->qual_val)) return g->qual_val;
    return gen_cstr(g->name ? g->name : "?");
}

static rt_val gen_prop_qual_set(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "__qualname__");
    if (n != 2 || !rt_val_is_str(a[1])) rt_fail("TypeError", "__qualname__ must be set to a string object");
    g->qual_val = a[1];
    return rt_val_none();
}

rt_val rt_agen_wrap(rt_val v)
{
    rt_agen_wrapped *w = (rt_agen_wrapped *)rt_obj_new(&agen_wrapped_class, sizeof(rt_agen_wrapped));
    w->v = v;
    return rt_val_obj(&w->base);
}

static void agen_init_hooks(rt_gen *g)
{
    if (g->ag_hooks_inited) return;
    g->ag_hooks_inited = 1;
    g->ag_finalizer = rt_agen_finalizer;
    if (!rt_val_is_none(g->ag_finalizer)) rt_gc_register_finalizer_unique(&g->base);
    if (!rt_val_is_none(rt_agen_firstiter)) {
        rt_val agv = rt_val_obj(&g->base);
        rt_val_call(rt_agen_firstiter, &agv, 1);
    }
}

static rt_val agen_del_slot(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "__del__");
    if (!rt_val_is_none(g->ag_finalizer) && g->state == GEN_SUSPENDED) {
        rt_val fin = g->ag_finalizer;
        g->ag_finalizer = rt_val_none();
        rt_val_call(fin, &a[0], 1);
    }
    return rt_val_none();
}

static rt_val aw_make(rt_gen *g, int kind, rt_val arg)
{
    agen_init_hooks(g);
    rt_aw *w = (rt_aw *)rt_obj_new(&aw_class, sizeof(rt_aw));
    w->g = g;
    w->kind = kind;
    w->arg = arg;
    return rt_val_obj(&w->base);
}

static rt_aw *aw_self(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || rt_val_obj_ptr(a[0])->cls != &aw_class) rt_fail("TypeError", "descriptor requires an 'async_generator_asend' object");
    return (rt_aw *)rt_val_obj_ptr(a[0]);
}

static rt_val aw_step(rt_aw *w, int mode, rt_val sent)
{
    rt_val out;
    if (w->done) rt_fail("RuntimeError", "cannot reuse already awaited __anext__()/asend()");
    if (w->kind == 2) {
        w->done = 1;
        gen_close_impl(w->g);
        gen_raise_stop(rt_val_none());
    }
    if (!w->started) {
        w->started = 1;
        if (mode == RT_GEN_SEND) {
            if (w->kind == 1) mode = RT_GEN_THROW;
            sent = w->arg;
        }
    }
    if (!gen_step(w->g, mode, sent, &out)) {
        w->done = 1;
        rt_raise_val(rt_val_class(&rt_exc_StopAsyncIteration));
    }
    if (rt_val_is_obj(out) && rt_val_obj_ptr(out)->cls == &agen_wrapped_class) {
        w->done = 1;
        gen_raise_stop(((rt_agen_wrapped *)rt_val_obj_ptr(out))->v);
    }
    return out;
}

static rt_val aw_next_slot(rt_val *a, int64_t n) { return aw_step(aw_self(a, n), RT_GEN_SEND, rt_val_none()); }
static rt_val aw_send_slot(rt_val *a, int64_t n)
{
    rt_aw *w = aw_self(a, n);
    if (n != 2) rt_fail("TypeError", "send() takes exactly one argument");
    return aw_step(w, RT_GEN_SEND, a[1]);
}
static rt_val aw_throw_slot(rt_val *a, int64_t n)
{
    rt_aw *w = aw_self(a, n);
    if (n < 2 || n > 4) rt_fail("TypeError", "throw expected at most 3 arguments");
    return aw_step(w, RT_GEN_THROW, gen_throw_exc(a, n));
}
static rt_val aw_close_slot(rt_val *a, int64_t n)
{
    rt_aw *w = aw_self(a, n);
    w->done = 1;
    return rt_val_none();
}

static rt_val agen_anext_slot(rt_val *a, int64_t n) { return aw_make(gen_self(a, n, "__anext__"), 0, rt_val_none()); }
static rt_val agen_asend_slot(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "asend");
    if (n != 2) rt_fail("TypeError", "asend() takes exactly one argument");
    return aw_make(g, 0, a[1]);
}
static rt_val agen_athrow_slot(rt_val *a, int64_t n)
{
    rt_gen *g = gen_self(a, n, "athrow");
    if (n < 2 || n > 4) rt_fail("TypeError", "athrow expected at most 3 arguments");
    return aw_make(g, 1, gen_throw_exc(a, n));
}
static rt_val agen_aclose_slot(rt_val *a, int64_t n) { return aw_make(gen_self(a, n, "aclose"), 2, rt_val_none()); }

/* await x: the iterator that `await` delegates to */
rt_iter rt_await_iter(rt_val x)
{
    rt_iter it;
    memset(&it, 0, sizeof it);
    it.kind = RT_IT_OBJ;
    if (rt_val_is_obj(x)) {
        const rt_class *c = rt_val_obj_ptr(x)->cls;
        rt_val f;
        bool bind;
        if (c == &rt_coro_class || c == &aw_class) {
            it.u.o = rt_val_obj_ptr(x);
            return it;
        }
        if (c == &rt_gen_class && ((rt_gen *)rt_val_obj_ptr(x))->iter_coro) {
            it.u.o = rt_val_obj_ptr(x);
            return it;
        }
        if (c == &coro_wrap_class) {
            it.u.o = &((rt_coro_wrap *)rt_val_obj_ptr(x))->g->base;
            return it;
        }
        if (obj_find(x, rt_name_c("__await__"), &f, &bind)) {
            rt_val r = rt_obj_call_method(x, rt_name_c("__await__"), NULL, 0);
            if (!rt_val_is_obj(r) || !mro_method(rt_val_obj_ptr(r)->cls, rt_name_c("__next__"), &f)) {
                rt_fail_fmt("TypeError", "__await__() returned non-iterator of type '%s'", tag_name(r));
            }
            it.u.o = rt_val_obj_ptr(r);
            return it;
        }
    }
    rt_fail_fmt("TypeError", "'%s' object can't be used in 'await' expression", tag_name(x));
}

/* async with: the awaitables of __aenter__ / __aexit__ (the compiled code awaits them) */
rt_val rt_with_aenter(rt_val mgr)
{
    rt_val f;
    bool bind;
    const rt_name *en = rt_name_c("__aenter__");
    bool has_e = rt_val_is_obj(mgr) && obj_find(mgr, en, &f, &bind);
    bool has_x = rt_val_is_obj(mgr) && obj_find(mgr, rt_name_c("__aexit__"), &f, &bind);
    if (!has_x) rt_fail_fmt("TypeError", "'%s' object does not support the asynchronous context manager protocol (missed __aexit__ method)", tag_name(mgr));
    if (!has_e) rt_fail_fmt("TypeError", "'%s' object does not support the asynchronous context manager protocol (missed __aenter__ method)", tag_name(mgr));
    return rt_obj_call_method(mgr, en, NULL, 0);
}

rt_val rt_with_aexit(rt_val mgr, rt_val exc)
{
    rt_val a[3];
    a[0] = rt_val_type(exc);
    a[1] = exc;
    a[2] = rt_val_none();
    return rt_obj_call_method(mgr, rt_name_c("__aexit__"), a, 3);
}

rt_val rt_with_aexit_none(rt_val mgr)
{
    rt_val a[3];
    a[0] = rt_val_none();
    a[1] = rt_val_none();
    a[2] = rt_val_none();
    return rt_obj_call_method(mgr, rt_name_c("__aexit__"), a, 3);
}

/* async for: aiter(x) and the awaitable of anext(it) */
rt_val rt_aiter(rt_val x)
{
    rt_val f;
    bool bind;
    if (!rt_val_is_obj(x) || !obj_find(x, rt_name_c("__aiter__"), &f, &bind)) {
        rt_fail_fmt("TypeError", "'async for' requires an object with __aiter__ method, got %s", tag_name(x));
    }
    rt_val r = rt_obj_call_method(x, rt_name_c("__aiter__"), NULL, 0);
    if (!rt_val_is_obj(r) || !obj_find(r, rt_name_c("__anext__"), &f, &bind)) {
        rt_fail_fmt("TypeError", "'async for' received an object from __aiter__ that does not implement __anext__: %s", tag_name(r));
    }
    return r;
}

rt_val rt_anext(rt_val it)
{
    return rt_obj_call_method(it, rt_name_c("__anext__"), NULL, 0);
}

#define GEN_FUNC(var, cfn, qual) static rt_func var = { .fn = cfn, .name = qual, .nparams = -1 }
GEN_FUNC(gnf_next, gen_next_slot, "generator.__next__");
GEN_FUNC(gnf_send, gen_send_slot, "generator.send");
GEN_FUNC(gnf_throw, gen_throw_slot, "generator.throw");
GEN_FUNC(gnf_close, gen_close_slot, "generator.close");
GEN_FUNC(gnf_iter, gen_iter_slot, "generator.__iter__");
GEN_FUNC(gnf_repr, gen_repr_slot, "generator.__repr__");
#define GEN_SLOT(label, fobj) RT_SLOT_FN(label, fobj)
static rt_slot gen_slots[] = { GEN_SLOT("__iter__", gnf_iter), GEN_SLOT("__next__", gnf_next), GEN_SLOT("send", gnf_send),
                               GEN_SLOT("throw", gnf_throw), GEN_SLOT("close", gnf_close), GEN_SLOT("__repr__", gnf_repr) };
rt_class rt_gen_class = { .name = "generator", .slots = gen_slots, .nslots = 6, .size = sizeof(rt_gen) };

GEN_FUNC(cof_wrapped_repr, gen_repr_slot, "async_generator_wrapped_value.__repr__");
static rt_slot wrapped_slots[] = { GEN_SLOT("__repr__", cof_wrapped_repr) };
GEN_FUNC(cof_aiter, gen_iter_slot, "async_generator.__aiter__");
GEN_FUNC(cof_anext, agen_anext_slot, "async_generator.__anext__");
GEN_FUNC(cof_asend, agen_asend_slot, "async_generator.asend");
GEN_FUNC(cof_athrow, agen_athrow_slot, "async_generator.athrow");
GEN_FUNC(cof_aclose, agen_aclose_slot, "async_generator.aclose");
GEN_FUNC(cof_adel, agen_del_slot, "async_generator.__del__");
GEN_FUNC(cof_awnext, aw_next_slot, "async_generator_asend.__next__");
GEN_FUNC(cof_awsend, aw_send_slot, "async_generator_asend.send");
GEN_FUNC(cof_awthrow, aw_throw_slot, "async_generator_asend.throw");
GEN_FUNC(cof_awclose, aw_close_slot, "async_generator_asend.close");
GEN_FUNC(cof_awiter, gen_iter_slot, "async_generator_asend.__iter__");
GEN_FUNC(cof_await, coro_await_slot, "coroutine.__await__");
GEN_FUNC(cwf_iter, gen_iter_slot, "coroutine_wrapper.__iter__");
GEN_FUNC(cwf_next, cw_next_slot, "coroutine_wrapper.__next__");
GEN_FUNC(cwf_send, cw_send_slot, "coroutine_wrapper.send");
GEN_FUNC(cwf_throw, cw_throw_slot, "coroutine_wrapper.throw");
GEN_FUNC(cwf_close, cw_close_slot, "coroutine_wrapper.close");
GEN_FUNC(gnf_p_running, gen_prop_running, "running");
GEN_FUNC(gnf_p_suspended, gen_prop_suspended, "suspended");
GEN_FUNC(gnf_p_state, gen_prop_state, "state");
GEN_FUNC(gnf_p_waiting, gen_prop_waiting, "waiting");
GEN_FUNC(gnf_p_origin, gen_prop_origin, "cr_origin");
GEN_FUNC(gnf_p_code, gen_prop_code, "code");
GEN_FUNC(gnf_p_frame, gen_prop_frame, "frame");
GEN_FUNC(gnf_p_name_get, gen_prop_name_get, "__name__");
GEN_FUNC(gnf_p_name_set, gen_prop_name_set, "__name__");
GEN_FUNC(gnf_p_qual_get, gen_prop_qual_get, "__qualname__");
GEN_FUNC(gnf_p_qual_set, gen_prop_qual_set, "__qualname__");
static rt_slot coro_slots[] = { GEN_SLOT("__await__", cof_await), GEN_SLOT("send", gnf_send), GEN_SLOT("throw", gnf_throw), GEN_SLOT("close", gnf_close), GEN_SLOT("__repr__", gnf_repr) };
static rt_slot cw_slots[] = { GEN_SLOT("__iter__", cwf_iter), GEN_SLOT("__next__", cwf_next), GEN_SLOT("send", cwf_send), GEN_SLOT("throw", cwf_throw), GEN_SLOT("close", cwf_close) };
static rt_slot agen_slots[] = { GEN_SLOT("__aiter__", cof_aiter), GEN_SLOT("__anext__", cof_anext), GEN_SLOT("asend", cof_asend),
                                GEN_SLOT("athrow", cof_athrow), GEN_SLOT("aclose", cof_aclose), GEN_SLOT("__repr__", gnf_repr),
                                GEN_SLOT("__del__", cof_adel) };
static rt_slot aw_slots[] = { GEN_SLOT("__await__", cof_awiter), GEN_SLOT("__iter__", cof_awiter), GEN_SLOT("__next__", cof_awnext),
                              GEN_SLOT("send", cof_awsend), GEN_SLOT("throw", cof_awthrow), GEN_SLOT("close", cof_awclose) };
rt_class rt_coro_class = { .name = "coroutine", .slots = coro_slots, .nslots = 5, .size = sizeof(rt_gen) };
rt_class rt_agen_class = { .name = "async_generator", .slots = agen_slots, .nslots = 7, .size = sizeof(rt_gen) };
static rt_class aw_class = { .name = "async_generator_asend", .slots = aw_slots, .nslots = 6, .size = sizeof(rt_aw) };
static rt_class agen_wrapped_class = { .name = "async_generator_wrapped_value", .slots = wrapped_slots, .nslots = 1, .size = sizeof(rt_agen_wrapped) };
static rt_class coro_wrap_class = { .name = "coroutine_wrapper", .slots = cw_slots, .nslots = 5, .size = sizeof(rt_coro_wrap) };

static void gen_set_ro_prop(rt_class *cls, const char *name, rt_func *getter)
{
    rt_val p = rt_property_new(rt_val_func(getter), rt_val_none(), rt_val_none(), rt_val_none());
    ntab_put((ntab **)&cls->extra, rt_name_c(name), p);
}

static void gen_set_rw_prop(rt_class *cls, const char *name, rt_func *getter, rt_func *setter)
{
    rt_val p = rt_property_new(rt_val_func(getter), rt_val_func(setter), rt_val_none(), rt_val_none());
    ntab_put((ntab **)&cls->extra, rt_name_c(name), p);
}

void rt_gen_init_props(void)
{
    static int done;
    if (done) return;
    done = 1;
    rt_class_init(&rt_gen_class);
    rt_class_init(&rt_coro_class);
    rt_class_init(&rt_agen_class);
    gen_set_ro_prop(&rt_gen_class, "gi_running", &gnf_p_running);
    gen_set_ro_prop(&rt_gen_class, "gi_suspended", &gnf_p_suspended);
    gen_set_ro_prop(&rt_gen_class, "gi_state", &gnf_p_state);
    gen_set_ro_prop(&rt_gen_class, "gi_frame", &gnf_p_frame);
    gen_set_ro_prop(&rt_gen_class, "gi_code", &gnf_p_code);
    gen_set_ro_prop(&rt_gen_class, "gi_yieldfrom", &gnf_p_waiting);
    gen_set_rw_prop(&rt_gen_class, "__name__", &gnf_p_name_get, &gnf_p_name_set);
    gen_set_rw_prop(&rt_gen_class, "__qualname__", &gnf_p_qual_get, &gnf_p_qual_set);

    gen_set_ro_prop(&rt_coro_class, "cr_running", &gnf_p_running);
    gen_set_ro_prop(&rt_coro_class, "cr_suspended", &gnf_p_suspended);
    gen_set_ro_prop(&rt_coro_class, "cr_state", &gnf_p_state);
    gen_set_ro_prop(&rt_coro_class, "cr_frame", &gnf_p_frame);
    gen_set_ro_prop(&rt_coro_class, "cr_code", &gnf_p_code);
    gen_set_ro_prop(&rt_coro_class, "cr_await", &gnf_p_waiting);
    gen_set_ro_prop(&rt_coro_class, "cr_origin", &gnf_p_origin);
    gen_set_rw_prop(&rt_coro_class, "__name__", &gnf_p_name_get, &gnf_p_name_set);
    gen_set_rw_prop(&rt_coro_class, "__qualname__", &gnf_p_qual_get, &gnf_p_qual_set);

    gen_set_ro_prop(&rt_agen_class, "ag_running", &gnf_p_running);
    gen_set_ro_prop(&rt_agen_class, "ag_suspended", &gnf_p_suspended);
    gen_set_ro_prop(&rt_agen_class, "ag_state", &gnf_p_state);
    gen_set_ro_prop(&rt_agen_class, "ag_frame", &gnf_p_frame);
    gen_set_ro_prop(&rt_agen_class, "ag_code", &gnf_p_code);
    gen_set_ro_prop(&rt_agen_class, "ag_await", &gnf_p_waiting);
    gen_set_rw_prop(&rt_agen_class, "__name__", &gnf_p_name_get, &gnf_p_name_set);
    gen_set_rw_prop(&rt_agen_class, "__qualname__", &gnf_p_qual_get, &gnf_p_qual_set);
}
