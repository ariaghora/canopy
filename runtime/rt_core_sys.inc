/* Native core `sys` (C in CPython: Python/sysmodule.c). Included by rt.c after rt_core_itertools.inc.
 * `sys.argv` is NOT here: the compiler only accepts len(sys.argv), sys.argv[k] and sys.argv[k:...] with a literal k >= 1 and emits them
 * against rt_argv (src/checker.odin, ck_sys_attr). The attributes below are the ones the import closure of Lib/random.py reads (os, posixpath,
 * ntpath, _collections_abc, types), each with the value of python3 3.15.3 on macOS (arm64) as printed by that interpreter when this file was
 * written; tests/dynamic/native_sys_attrs.py compares them with the python3 that runs the tests, so a machine that differs fails there.
 * Not here (compile error with the name in the message): version, version_info, path, executable, flags, stdin/stdout/stderr, exit, ...
 * (docs/GAPS.md). */

static rt_class sys_locals_class = { .name = "FrameLocalsProxy", .size = sizeof(rt_obj) };

static rt_val sys_getfilesystemencoding(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "getfilesystemencoding() takes no arguments (%lld given)", (long long)n);
    return sys_cstr("utf-8");
}

static rt_val sys_getfilesystemencodeerrors(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "getfilesystemencodeerrors() takes no arguments (%lld given)", (long long)n);
    return sys_cstr("surrogateescape");
}

static rt_val sys_audit(rt_val *a, int64_t n)
{
    if (n < 1) rt_fail_fmt("TypeError", "audit() missing 1 required positional argument: 'event'");
    if (!rt_val_is_str(a[0])) rt_fail_fmt("TypeError", "audit() argument 'event' must be str, not %s", tag_name(a[0]));
    return rt_val_none();
}

static rt_val sys_get_cpu_count_config(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "_get_cpu_count_config() takes no arguments (%lld given)", (long long)n);
    return rt_val_int(-1);
}

static const char *sys_frame_mod_name(int64_t depth)
{
    rt_thread_state *ts = rt_tls_get();
    if (depth < 0) depth = 0;
    int64_t idx = (int64_t)ts->mod_frame_top - 1 - depth;
    if (idx >= 0 && idx < 256 && ts->mod_frame_stack[idx]) return ts->mod_frame_stack[idx];
    return "__main__";
}

static rt_dict *sys_frame_globals_for(const char *mname)
{
    if (strcmp(mname, "__main__") == 0) return rt_globals_dict();
    rt_dict *mods = rt_sys_modules();
    rt_val mod;
    if (mods && rt_dict_lookup(mods, sys_cstr(mname), &mod) && rt_val_is_obj(mod)) {
        rt_val dv = rt_val_getattr_default(mod, rt_name_c("__dict__"), rt_val_none());
        if (rt_val_is_dict(dv)) return rt_val_dict_ptr(dv);
    }
    rt_dict *fg = rt_dict_new();
    rt_dict_set(fg, sys_cstr("__name__"), sys_cstr(mname));
    return fg;
}

static rt_val sys_getframe(rt_val *a, int64_t n)
{
    if (n > 1) rt_fail_fmt("TypeError", "_getframe expected at most 1 argument, got %lld", (long long)n);
    if (n == 1 && !(rt_val_is_int(a[0]) || rt_val_is_bool(a[0]))) {
        rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(a[0]));
    }
    int64_t depth = (n == 1) ? (rt_val_is_bool(a[0]) ? (rt_val_bval(a[0]) ? 1 : 0) : rt_val_i48(a[0])) : 0;
    rt_exc_init();
    rt_class_init(&rt_type_frame);
    rt_class_init(&sys_locals_class);
    const char *mname = sys_frame_mod_name(depth);
    const char *bname = sys_frame_mod_name(depth + 1);
    rt_dict *fg = sys_frame_globals_for(mname);
    rt_dict *bfg = (strcmp(bname, mname) == 0) ? fg : sys_frame_globals_for(bname);
    rt_val ns_top = rt_cls_ns_top > 0 ? rt_cls_ns_stack[rt_cls_ns_top - 1] : rt_val_dict(rt_dict_new());
    rt_obj *co = rt_obj_new(&rt_type_code, sizeof(rt_obj));
    rt_val empty_t = rt_val_tuple(rt_tuple_empty());
    nm_set(co, "co_filename", sys_cstr("<compiled>"));
    nm_set(co, "co_name", sys_cstr("<module>"));
    nm_set(co, "co_qualname", sys_cstr("<module>"));
    nm_set(co, "co_firstlineno", rt_val_int(1));
    nm_set(co, "co_argcount", rt_val_int(0));
    nm_set(co, "co_posonlyargcount", rt_val_int(0));
    nm_set(co, "co_kwonlyargcount", rt_val_int(0));
    nm_set(co, "co_nlocals", rt_val_int(0));
    nm_set(co, "co_flags", rt_val_int(0));
    nm_set(co, "co_varnames", empty_t);
    nm_set(co, "co_consts", empty_t);
    nm_set(co, "co_names", empty_t);
    nm_set(co, "co_freevars", empty_t);
    nm_set(co, "co_cellvars", empty_t);
    nm_set(co, "co_code", rt_bytes_lit("", 0));
    rt_obj *fb = rt_obj_new(&rt_type_frame, sizeof(rt_obj));
    nm_set(fb, "f_code", rt_val_obj(co));
    nm_set(fb, "f_locals", ns_top);
    nm_set(fb, "f_globals", rt_val_dict(bfg));
    nm_set(fb, "f_builtins", rt_val_dict(rt_dict_new()));
    nm_set(fb, "f_back", rt_val_none());
    nm_set(fb, "f_lineno", rt_val_int(1));
    nm_set(fb, "f_lasti", rt_val_int(0));
    rt_obj *f = rt_obj_new(&rt_type_frame, sizeof(rt_obj));
    nm_set(f, "f_code", rt_val_obj(co));
    nm_set(f, "f_locals", (depth >= 2 && rt_cls_ns_top > 0) ? ns_top : rt_val_obj(rt_obj_new(&sys_locals_class, sizeof(rt_obj))));
    nm_set(f, "f_globals", rt_val_dict(fg));
    nm_set(f, "f_builtins", rt_val_dict(rt_dict_new()));
    nm_set(f, "f_back", rt_val_obj(fb));
    nm_set(f, "f_lineno", rt_val_int(1));
    nm_set(f, "f_lasti", rt_val_int(0));
    return rt_val_obj(f);
}

static rt_val sys_getframemodulename(rt_val *a, int64_t n)
{
    if (n > 1) rt_fail_fmt("TypeError", "_getframemodulename expected at most 1 argument, got %lld", (long long)n);
    if (n == 1 && !(rt_val_is_int(a[0]) || rt_val_is_bool(a[0])))
        rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(a[0]));
    int64_t depth = (n == 1) ? (rt_val_is_bool(a[0]) ? (rt_val_bval(a[0]) ? 1 : 0) : rt_val_i48(a[0])) : 0;
    return sys_cstr(sys_frame_mod_name(depth));
}

static rt_val sys_intern(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "sys.intern() takes exactly one argument (%lld given)", (long long)n);
    if (!rt_val_is_str(a[0])) rt_fail_fmt("TypeError", "intern() argument must be str, not %s", tag_name(a[0]));
    return a[0];
}

static rt_val sys_getsizeof(rt_val *a, int64_t n)
{
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "getsizeof() takes 1 or 2 arguments (%lld given)", (long long)n);
    (void)a;
    return rt_val_int(64);
}

static rt_val sys_get_int_max_str_digits(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "get_int_max_str_digits() takes no arguments (%lld given)", (long long)n);
    return rt_val_int(4300);
}

static int64_t sys_recursion_limit_val = RT_RECURSION_LIMIT;

static rt_val sys_getrecursionlimit(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "getrecursionlimit() takes no arguments (%lld given)", (long long)n);
    return rt_val_int(sys_recursion_limit_val);
}

static rt_val sys_setrecursionlimit(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "setrecursionlimit() takes exactly one argument (%lld given)", (long long)n);
    int64_t v = rt_val_as_int(a[0]);
    if (v < 1) rt_fail("ValueError", "recursion limit must be greater or equal than 1");
    sys_recursion_limit_val = v;
    return rt_val_none();
}

SYS_FUNC(sysf_getfilesystemencoding, sys_getfilesystemencoding, "getfilesystemencoding");
SYS_FUNC(sysf_getfilesystemencodeerrors, sys_getfilesystemencodeerrors, "getfilesystemencodeerrors");
SYS_FUNC(sysf_audit, sys_audit, "audit");
SYS_FUNC(sysf_cpu_count, sys_get_cpu_count_config, "_get_cpu_count_config");
SYS_FUNC(sysf_getframe, sys_getframe, "_getframe");
SYS_FUNC(sysf_getframemodulename, sys_getframemodulename, "_getframemodulename");
SYS_FUNC(sysf_intern, sys_intern, "intern");
SYS_FUNC(sysf_getsizeof, sys_getsizeof, "getsizeof");
SYS_FUNC(sysf_int_max_digits, sys_get_int_max_str_digits, "get_int_max_str_digits");
SYS_FUNC(sysf_getrecursionlimit, sys_getrecursionlimit, "getrecursionlimit");
SYS_FUNC(sysf_setrecursionlimit, sys_setrecursionlimit, "setrecursionlimit");
static rt_val sys_excepthook(rt_val *a, int64_t n)
{
    if (n != 3) rt_fail_fmt("TypeError", "excepthook() takes exactly 3 arguments (%lld given)", (long long)n);
    rt_str s = rt_val_to_str(a[1]);
    const char *tn = rt_val_is_class(a[0]) ? rt_val_class_ptr(a[0])->name : tag_name(a[1]);
    if (s.len > 0) fprintf(stderr, "%s: %.*s\n", tn, (int)s.len, s.p);
    else fprintf(stderr, "%s\n", tn);
    return rt_val_none();
}
static rt_val sys_displayhook(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "sys.displayhook() takes exactly one argument (%lld given)", (long long)n);
    rt_val o = a[0];
    if (rt_val_is_none(o)) return rt_val_none();
    rt_dict *mods = rt_sys_modules();
    rt_val bi_mod;
    bool has_bi = rt_dict_lookup(mods, rt_val_str(RT_STR("builtins")), &bi_mod);
    if (!has_bi && rt_native_module_exists("builtins")) {
        bi_mod = rt_native_module("builtins");
        has_bi = true;
    }
    if (has_bi && rt_val_is_obj(bi_mod)) rt_val_setattr(bi_mod, rt_name_c("_"), rt_val_none());
    rt_val sys_mod = rt_native_module("sys");
    rt_val miss = rt_val_dummy();
    rt_val out = rt_val_getattr_default(sys_mod, rt_name_c("stdout"), miss);
    if (rt_val_is_dummy(out) || rt_val_is_none(out)) rt_fail("RuntimeError", "lost sys.stdout");
    rt_str rep = rt_val_repr(o);
    rt_val rep_v = rt_val_str(rep);
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        rt_val_call_method(out, "write", &rep_v, 1);
        rt_try_pop(&t);
    } else {
        rt_val exc = rt_try_caught(&t);
        if (!rt_val_is_obj(exc) || !rt_class_is_subclass(rt_val_obj_ptr(exc)->cls, &rt_exc_UnicodeEncodeError))
            rt_raise_val(exc);
        rt_val enc = rt_val_getattr_default(out, rt_name_c("encoding"), miss);
        if (rt_val_is_dummy(enc) || rt_val_is_none(enc)) enc = rt_val_str(RT_STR("utf-8"));
        rt_val enc_args[2] = { enc, rt_val_str(RT_STR("backslashreplace")) };
        rt_val raw = rt_val_call_method(rep_v, "encode", enc_args, 2);
        rt_val buf = rt_val_getattr_default(out, rt_name_c("buffer"), miss);
        if (!rt_val_is_dummy(buf) && !rt_val_is_none(buf)) {
            rt_val_call_method(buf, "write", &raw, 1);
        } else {
            rt_val dec_args[2] = { enc, rt_val_str(RT_STR("strict")) };
            rt_val esc = rt_val_call_method(raw, "decode", dec_args, 2);
            rt_val_call_method(out, "write", &esc, 1);
        }
    }
    rt_val nl_v = rt_val_str(RT_STR("\n"));
    rt_val_call_method(out, "write", &nl_v, 1);
    if (has_bi && rt_val_is_obj(bi_mod)) rt_val_setattr(bi_mod, rt_name_c("_"), o);
    return rt_val_none();
}
static rt_val sys_exc_info(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "exc_info() takes no arguments (%lld given)", (long long)n);
    rt_val active = rt_active_exc();
    if (rt_val_is_obj(active)) {
        rt_val items[3] = { rt_val_class(rt_val_obj_ptr(active)->cls), active, rt_exc_get_tb(active) };
        return rt_val_tuple(rt_tuple_from(3, items));
    }
    rt_val items[3] = { rt_val_none(), rt_val_none(), rt_val_none() };
    return rt_val_tuple(rt_tuple_from(3, items));
}
static rt_val sys_exception(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "exception() takes no arguments (%lld given)", (long long)n);
    rt_val active = rt_active_exc();
    return rt_val_is_obj(active) ? active : rt_val_none();
}
static rt_val sys_exit(rt_val *a, int64_t n)
{
    if (n > 1) rt_fail_fmt("TypeError", "exit expected at most 1 argument, got %lld", (long long)n);
    rt_val code = (n == 0) ? rt_val_none() : a[0];
    rt_val e = (n == 0 || rt_val_is_none(a[0])) ? rt_exc_make(&rt_exc_SystemExit, 0, NULL)
                                                 : rt_exc_make(&rt_exc_SystemExit, 1, &a[0]);
    rt_obj_extra_put(rt_val_obj_ptr(e), rt_name_c("code"), code);
    rt_raise_val(e);
}
static rt_val sys_trace_fn = RT_VAL_NONE_INIT;
static rt_val sys_profile_fn = RT_VAL_NONE_INIT;
static int sys_hooks_rooted;

static void sys_root_hooks(void)
{
    if (!sys_hooks_rooted) {
        sys_hooks_rooted = 1;
        rt_gc_add_root(&sys_trace_fn, sizeof sys_trace_fn);
        rt_gc_add_root(&sys_profile_fn, sizeof sys_profile_fn);
        rt_gc_add_root(&rt_agen_firstiter, sizeof rt_agen_firstiter);
        rt_gc_add_root(&rt_agen_finalizer, sizeof rt_agen_finalizer);
    }
}

static rt_val sys_is_finalizing(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "is_finalizing() takes no arguments (%lld given)", (long long)n);
    return rt_val_bool(rt_finalizing != 0);
}

static bool sys_is_callable(rt_val v)
{
    if (rt_val_is_func(v) || rt_val_is_bound(v) || rt_val_is_class(v)) return true;
    rt_val ignore;
    return rt_val_is_obj(v) && mro_method(rt_val_obj_ptr(v)->cls, rt_name_c("__call__"), &ignore);
}

static rt_class *const sys_agh_bases[] = { &rt_type_tuple };
static rt_class sys_agh_class;
static int sys_agh_inited;

static rt_val sys_agh_repr(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &sys_agh_class))
        rt_fail("TypeError", "descriptor '__repr__' requires an 'asyncgen_hooks' object");
    rt_pobj *po = (rt_pobj *)rt_val_obj_ptr(a[0]);
    rt_val fi = (rt_val_is_tuple(po->payload) && rt_val_tuple_ptr(po->payload)->len >= 1) ? rt_val_tuple_ptr(po->payload)->items[0] : rt_val_none();
    rt_val fin = (rt_val_is_tuple(po->payload) && rt_val_tuple_ptr(po->payload)->len >= 2) ? rt_val_tuple_ptr(po->payload)->items[1] : rt_val_none();
    size_t mark = g_sb.len;
    sb_puts("asyncgen_hooks(firstiter=");
    rt_str r0 = rt_val_repr(fi);
    sb_put(r0.p, (size_t)r0.len);
    sb_puts(", finalizer=");
    rt_str r1 = rt_val_repr(fin);
    sb_put(r1.p, (size_t)r1.len);
    sb_putc(')');
    return rt_val_str(sb_take(mark));
}

SYS_FUNC(sysf_agh_repr, sys_agh_repr, "asyncgen_hooks.__repr__");
static rt_slot sys_agh_slots[] = {
    RT_SLOT_FN("__repr__", sysf_agh_repr),
};
static rt_class sys_agh_class = {
    .name = "asyncgen_hooks",
    .slots = sys_agh_slots,
    .nslots = 1,
    .size = sizeof(rt_pobj),
    .bases = sys_agh_bases,
    .nbases = 1,
};

static rt_val sys_get_asyncgen_hooks(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "get_asyncgen_hooks() takes no arguments (%lld given)", (long long)n);
    rt_cls_enable();
    if (!sys_agh_inited) {
        sys_agh_inited = 1;
        rt_class_init(&sys_agh_class);
        ntab_put((ntab **)&sys_agh_class.extra, rt_name_c("n_fields"), rt_val_int(2));
        ntab_put((ntab **)&sys_agh_class.extra, rt_name_c("n_sequence_fields"), rt_val_int(2));
        ntab_put((ntab **)&sys_agh_class.extra, rt_name_c("n_unnamed_fields"), rt_val_int(0));
    }
    rt_val vals[2] = { rt_agen_firstiter, rt_agen_finalizer };
    rt_pobj *po = (rt_pobj *)rt_obj_new(&sys_agh_class, sizeof(rt_pobj));
    po->payload = rt_val_tuple(rt_tuple_from(2, vals));
    nm_set(&po->hdr, "firstiter", vals[0]);
    nm_set(&po->hdr, "finalizer", vals[1]);
    return rt_val_obj(&po->hdr);
}

static rt_val sys_set_asyncgen_hooks(rt_val *a, int64_t n)
{
    (void)n;
    rt_val fi = a[0];
    rt_val fin = a[1];
    if (!rt_val_is_dummy(fi) && !rt_val_is_none(fi) && !sys_is_callable(fi))
        rt_fail_fmt("TypeError", "callable firstiter expected, got %s", tag_name(fi));
    if (!rt_val_is_dummy(fin) && !rt_val_is_none(fin) && !sys_is_callable(fin))
        rt_fail_fmt("TypeError", "callable finalizer expected, got %s", tag_name(fin));
    sys_root_hooks();
    if (!rt_val_is_dummy(fi)) rt_agen_firstiter = fi;
    if (!rt_val_is_dummy(fin)) rt_agen_finalizer = fin;
    return rt_val_none();
}

static const char *const sys_agh_pnames[] = { "firstiter", "finalizer" };
static rt_val sys_agh_defaults[2] = { RT_VAL_DUMMY_INIT, RT_VAL_DUMMY_INIT };
static rt_func sysf_set_asyncgen_hooks = {
    .fn = sys_set_asyncgen_hooks, .name = "set_asyncgen_hooks",
    .nparams = 2, .ndefaults = 2, .defaults = sys_agh_defaults, .pnames = sys_agh_pnames,
};
SYS_FUNC(sysf_get_asyncgen_hooks, sys_get_asyncgen_hooks, "get_asyncgen_hooks");
SYS_FUNC(sysf_is_finalizing, sys_is_finalizing, "is_finalizing");

static rt_val sys_settrace(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "settrace() takes exactly 1 argument (%lld given)", (long long)n);
    sys_root_hooks();
    sys_trace_fn = a[0];
    return rt_val_none();
}

static rt_val sys_gettrace(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "gettrace() takes no arguments (%lld given)", (long long)n);
    return sys_trace_fn;
}

static rt_val sys_setprofile(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "setprofile() takes exactly 1 argument (%lld given)", (long long)n);
    sys_root_hooks();
    sys_profile_fn = a[0];
    return rt_val_none();
}

static rt_val sys_getprofile(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "getprofile() takes no arguments (%lld given)", (long long)n);
    return sys_profile_fn;
}

SYS_FUNC(sysf_excepthook, sys_excepthook, "excepthook");
SYS_FUNC(sysf_displayhook, sys_displayhook, "displayhook");
SYS_FUNC(sysf_exc_info, sys_exc_info, "exc_info");
SYS_FUNC(sysf_exception, sys_exception, "exception");
SYS_FUNC(sysf_exit, sys_exit, "exit");
SYS_FUNC(sysf_settrace, sys_settrace, "settrace");
SYS_FUNC(sysf_gettrace, sys_gettrace, "gettrace");
SYS_FUNC(sysf_setprofile, sys_setprofile, "setprofile");
SYS_FUNC(sysf_getprofile, sys_getprofile, "getprofile");
SYS_FUNC(sysf_settraceall, sys_settrace, "_settraceallthreads");
SYS_FUNC(sysf_setprofileall, sys_setprofile, "_setprofileallthreads");

/* PEP 669 sys.monitoring namespace (Python/instrumentation.c) */
static rt_val sysmon_tools[6];
static int64_t sysmon_events[6];
static bool sysmon_rooted;

static void sysmon_ensure_roots(void)
{
    if (!sysmon_rooted) {
        sysmon_rooted = true;
        for (int i = 0; i < 6; i++) sysmon_tools[i] = rt_val_none();
        rt_gc_add_root(sysmon_tools, sizeof sysmon_tools);
    }
}

static int sysmon_check_id(rt_val v)
{
    int64_t id = rt_val_as_int(v);
    if (id < 0 || id >= 6) rt_fail_fmt("ValueError", "tool_id must be in range(6), got %lld", (long long)id);
    return (int)id;
}

static rt_val sysmon_get_tool(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "get_tool() takes exactly one argument (%lld given)", (long long)n);
    sysmon_ensure_roots();
    return sysmon_tools[sysmon_check_id(a[0])];
}

static rt_val sysmon_use_tool_id(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "use_tool_id() takes exactly 2 arguments (%lld given)", (long long)n);
    sysmon_ensure_roots();
    int id = sysmon_check_id(a[0]);
    if (!rt_val_is_none(sysmon_tools[id])) rt_fail_fmt("ValueError", "tool %d is already in use", id);
    sysmon_tools[id] = a[1];
    return rt_val_none();
}

static rt_val sysmon_clear_tool_id(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "clear_tool_id() takes exactly one argument (%lld given)", (long long)n);
    sysmon_ensure_roots();
    sysmon_events[sysmon_check_id(a[0])] = 0;
    return rt_val_none();
}

static rt_val sysmon_free_tool_id(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "free_tool_id() takes exactly one argument (%lld given)", (long long)n);
    sysmon_ensure_roots();
    int id = sysmon_check_id(a[0]);
    sysmon_tools[id] = rt_val_none();
    sysmon_events[id] = 0;
    return rt_val_none();
}

static rt_val sysmon_get_events(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "get_events() takes exactly one argument (%lld given)", (long long)n);
    sysmon_ensure_roots();
    return rt_val_int(sysmon_events[sysmon_check_id(a[0])]);
}

static rt_val sysmon_set_events(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "set_events() takes exactly 2 arguments (%lld given)", (long long)n);
    sysmon_ensure_roots();
    int id = sysmon_check_id(a[0]);
    sysmon_events[id] = rt_val_as_int(a[1]);
    return rt_val_none();
}

static rt_val sysmon_get_local_events(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "get_local_events() takes exactly 2 arguments (%lld given)", (long long)n);
    (void)sysmon_check_id(a[0]);
    return rt_val_int(0);
}

static rt_val sysmon_set_local_events(rt_val *a, int64_t n)
{
    if (n != 3) rt_fail_fmt("TypeError", "set_local_events() takes exactly 3 arguments (%lld given)", (long long)n);
    (void)sysmon_check_id(a[0]);
    return rt_val_none();
}

static rt_val sysmon_register_callback(rt_val *a, int64_t n)
{
    if (n != 3) rt_fail_fmt("TypeError", "register_callback() takes exactly 3 arguments (%lld given)", (long long)n);
    (void)sysmon_check_id(a[0]);
    return rt_val_none();
}

static rt_val sysmon_restart_events(rt_val *a, int64_t n)
{
    (void)a; (void)n;
    return rt_val_none();
}

SYS_FUNC(sysmonf_get_tool, sysmon_get_tool, "get_tool");
SYS_FUNC(sysmonf_use_tool_id, sysmon_use_tool_id, "use_tool_id");
SYS_FUNC(sysmonf_clear_tool_id, sysmon_clear_tool_id, "clear_tool_id");
SYS_FUNC(sysmonf_free_tool_id, sysmon_free_tool_id, "free_tool_id");
SYS_FUNC(sysmonf_get_events, sysmon_get_events, "get_events");
SYS_FUNC(sysmonf_set_events, sysmon_set_events, "set_events");
SYS_FUNC(sysmonf_get_local_events, sysmon_get_local_events, "get_local_events");
SYS_FUNC(sysmonf_set_local_events, sysmon_set_local_events, "set_local_events");
SYS_FUNC(sysmonf_register_callback, sysmon_register_callback, "register_callback");
SYS_FUNC(sysmonf_restart_events, sysmon_restart_events, "restart_events");

static void nm_build_sys(rt_obj *m)
{
    static const char *const builtin_names[] = {
        "_abc", "_ast", "_asyncio", "_codecs", "_collections", "_contextvars", "_datetime", "_functools", "_imp", "_io", "_locale", "_opcode",
        "_operator", "_signal", "_sre", "_stat", "_string", "_suggestions", "_symtable", "_sysconfig", "_thread", "_tokenize", "_tracemalloc",
        "_types", "_typing", "_warnings", "_weakref", "atexit", "builtins", "errno", "faulthandler", "gc", "itertools", "marshal", "posix", "pwd",
        "sys", "time",
    };
    int64_t nb = (int64_t)(sizeof builtin_names / sizeof builtin_names[0]);
    rt_tuple *names = rt_tuple_new(nb);
    for (int64_t i = 0; i < nb; i++) names->items[i] = sys_cstr(builtin_names[i]);
    nm_set(m, "builtin_module_names", rt_val_tuple(names));
    nm_set(m, "platform", sys_cstr("darwin"));
    nm_set(m, "byteorder", sys_cstr("little"));
    nm_set(m, "maxsize", rt_val_int(INT64_MAX));
    nm_set(m, "prefix", sys_cstr("/usr/local"));
    nm_set(m, "base_prefix", sys_cstr("/usr/local"));
    nm_set(m, "exec_prefix", sys_cstr("/usr/local"));
    nm_set(m, "base_exec_prefix", sys_cstr("/usr/local"));
    nm_set(m, "executable", sys_cstr(""));
    nm_set(m, "maxunicode", rt_val_int(1114111));
    nm_set(m, "hexversion", rt_val_int(0x30f03f0));
    nm_set(m, "version", sys_cstr("3.15.3 (main, Canopy) [C11]"));
    nm_set(m, "abiflags", sys_cstr(""));
    nm_set(m, "getfilesystemencoding", sys_func_val(&sysf_getfilesystemencoding));
    nm_set(m, "getfilesystemencodeerrors", sys_func_val(&sysf_getfilesystemencodeerrors));
    nm_set(m, "audit", sys_func_val(&sysf_audit));
    nm_set(m, "_get_cpu_count_config", sys_func_val(&sysf_cpu_count));
    nm_set(m, "_getframe", sys_func_val(&sysf_getframe));
    nm_set(m, "_getframemodulename", sys_func_val(&sysf_getframemodulename));
    nm_set(m, "intern", sys_func_val(&sysf_intern));
    nm_set(m, "getsizeof", sys_func_val(&sysf_getsizeof));
    nm_set(m, "get_int_max_str_digits", sys_func_val(&sysf_int_max_digits));
    nm_set(m, "getrecursionlimit", sys_func_val(&sysf_getrecursionlimit));
    nm_set(m, "setrecursionlimit", sys_func_val(&sysf_setrecursionlimit));
    nm_set(m, "excepthook", sys_func_val(&sysf_excepthook));
    nm_set(m, "__excepthook__", sys_func_val(&sysf_excepthook));
    nm_set(m, "displayhook", sys_func_val(&sysf_displayhook));
    nm_set(m, "__displayhook__", sys_func_val(&sysf_displayhook));
    nm_set(m, "exc_info", sys_func_val(&sysf_exc_info));
    nm_set(m, "exception", sys_func_val(&sysf_exception));
    nm_set(m, "settrace", sys_func_val(&sysf_settrace));
    nm_set(m, "gettrace", sys_func_val(&sysf_gettrace));
    nm_set(m, "setprofile", sys_func_val(&sysf_setprofile));
    nm_set(m, "getprofile", sys_func_val(&sysf_getprofile));
    nm_set(m, "_settraceallthreads", sys_func_val(&sysf_settraceall));
    nm_set(m, "_setprofileallthreads", sys_func_val(&sysf_setprofileall));
    nm_set(m, "get_asyncgen_hooks", sys_func_val(&sysf_get_asyncgen_hooks));
    nm_set(m, "set_asyncgen_hooks", sys_func_val(&sysf_set_asyncgen_hooks));
    nm_set(m, "is_finalizing", sys_func_val(&sysf_is_finalizing));
    rt_val vi[5] = { rt_val_int(3), rt_val_int(15), rt_val_int(3), sys_cstr("final"), rt_val_int(0) };
    nm_set(m, "version_info", rt_val_tuple(rt_tuple_from(5, vi)));
    nm_set(m, "warnoptions", rt_val_list(rt_list_new()));
    rt_class_init(&itl_ns_class);
    rt_obj *impl = rt_obj_new(&itl_ns_class, sizeof(rt_obj));
    nm_set(impl, "name", sys_cstr("cpython"));
    nm_set(impl, "cache_tag", sys_cstr("cpython-315"));
    nm_set(impl, "version", rt_val_tuple(rt_tuple_from(5, vi)));
    nm_set(impl, "hexversion", rt_val_int(0x30f03f0));
    nm_set(impl, "_multiarch", sys_cstr("darwin"));
    nm_set(m, "implementation", rt_val_obj(impl));
    rt_obj *hinfo = rt_obj_new(&itl_ns_class, sizeof(rt_obj));
    nm_set(hinfo, "width", rt_val_int(64));
    nm_set(hinfo, "modulus", rt_val_int(2305843009213693951LL));
    nm_set(hinfo, "inf", rt_val_int(314159));
    nm_set(hinfo, "nan", rt_val_int(0));
    nm_set(hinfo, "imag", rt_val_int(1000003));
    nm_set(hinfo, "algorithm", sys_cstr("siphash13"));
    nm_set(hinfo, "hash_bits", rt_val_int(64));
    nm_set(hinfo, "seed_bits", rt_val_int(128));
    nm_set(hinfo, "cutoff", rt_val_int(0));
    nm_set(m, "hash_info", rt_val_obj(hinfo));
    rt_obj *iinfo = rt_obj_new(&itl_ns_class, sizeof(rt_obj));
    nm_set(iinfo, "bits_per_digit", rt_val_int(30));
    nm_set(iinfo, "sizeof_digit", rt_val_int(4));
    nm_set(iinfo, "default_max_str_digits", rt_val_int(4300));
    nm_set(iinfo, "str_digits_check_threshold", rt_val_int(640));
    nm_set(m, "int_info", rt_val_obj(iinfo));
    rt_obj *finfo = rt_obj_new(&itl_ns_class, sizeof(rt_obj));
    nm_set(finfo, "max", rt_val_float(1.7976931348623157e+308));
    nm_set(finfo, "max_exp", rt_val_int(1024));
    nm_set(finfo, "max_10_exp", rt_val_int(308));
    nm_set(finfo, "min", rt_val_float(2.2250738585072014e-308));
    nm_set(finfo, "min_exp", rt_val_int(-1021));
    nm_set(finfo, "min_10_exp", rt_val_int(-307));
    nm_set(finfo, "dig", rt_val_int(15));
    nm_set(finfo, "mant_dig", rt_val_int(53));
    nm_set(finfo, "epsilon", rt_val_float(2.220446049250313e-16));
    nm_set(finfo, "radix", rt_val_int(2));
    nm_set(finfo, "rounds", rt_val_int(1));
    nm_set(m, "float_info", rt_val_obj(finfo));
    rt_obj *fl = rt_obj_new(&itl_ns_class, sizeof(rt_obj));
    nm_set(fl, "debug", rt_val_int(0));
    nm_set(fl, "inspect", rt_val_int(0));
    nm_set(fl, "interactive", rt_val_int(0));
    nm_set(fl, "optimize", rt_val_int(0));
    nm_set(fl, "dont_write_bytecode", rt_val_int(0));
    nm_set(fl, "no_user_site", rt_val_int(0));
    nm_set(fl, "no_site", rt_val_int(0));
    nm_set(fl, "ignore_environment", rt_val_int(0));
    nm_set(fl, "verbose", rt_val_int(0));
    nm_set(fl, "bytes_warning", rt_val_int(0));
    nm_set(fl, "quiet", rt_val_int(0));
    nm_set(fl, "hash_randomization", rt_val_int(1));
    nm_set(fl, "isolated", rt_val_int(0));
    nm_set(fl, "dev_mode", rt_val_bool(0));
    nm_set(fl, "utf8_mode", rt_val_int(0));
    nm_set(fl, "warn_default_encoding", rt_val_int(0));
    nm_set(fl, "safe_path", rt_val_bool(0));
    nm_set(fl, "int_max_str_digits", rt_val_int(4300));
    nm_set(fl, "context_aware_warnings", rt_val_bool(0));
    nm_set(fl, "thread_inherit_context", rt_val_bool(0));
    nm_set(m, "flags", rt_val_obj(fl));
    nm_set(m, "exit", rt_val_func(&sysf_exit));
    nm_set(m, "modules", rt_val_dict(rt_sys_modules()));
    nm_set(m, "meta_path", rt_val_list(rt_list_new()));
    nm_set(m, "path", rt_val_list(rt_list_new()));
    nm_set(m, "path_hooks", rt_val_list(rt_list_new()));
    nm_set(m, "path_importer_cache", rt_val_dict(rt_dict_new()));
    nm_set(m, "dont_write_bytecode", rt_val_bool(0));
    nm_set(m, "pycache_prefix", rt_val_none());
    nm_set(m, "_stdlib_dir", rt_val_none());
    nm_set(m, "_xoptions", rt_val_dict(rt_dict_new()));
    nm_set(m, "_framework", sys_cstr(""));
    nm_set(m, "_home", rt_val_none());
    nm_set(m, "platlibdir", sys_cstr("lib"));
    {
        rt_val monv = rt_mod_new(RT_STR("sys.monitoring"));
        rt_obj *mon = rt_val_obj_ptr(monv);
        rt_obj *evs = rt_obj_new(&itl_ns_class, sizeof(rt_obj));
        nm_set(evs, "NO_EVENTS", rt_val_int(0));
        nm_set(evs, "PY_START", rt_val_int(1));
        nm_set(evs, "PY_RESUME", rt_val_int(2));
        nm_set(evs, "PY_RETURN", rt_val_int(4));
        nm_set(evs, "PY_YIELD", rt_val_int(8));
        nm_set(evs, "CALL", rt_val_int(16));
        nm_set(evs, "LINE", rt_val_int(32));
        nm_set(evs, "INSTRUCTION", rt_val_int(64));
        nm_set(evs, "JUMP", rt_val_int(128));
        nm_set(evs, "BRANCH_LEFT", rt_val_int(256));
        nm_set(evs, "BRANCH_RIGHT", rt_val_int(512));
        nm_set(evs, "STOP_ITERATION", rt_val_int(1024));
        nm_set(evs, "RAISE", rt_val_int(2048));
        nm_set(evs, "EXCEPTION_HANDLED", rt_val_int(4096));
        nm_set(evs, "PY_UNWIND", rt_val_int(8192));
        nm_set(evs, "PY_THROW", rt_val_int(16384));
        nm_set(evs, "RERAISE", rt_val_int(32768));
        nm_set(evs, "C_RETURN", rt_val_int(65536));
        nm_set(evs, "C_RAISE", rt_val_int(131072));
        nm_set(evs, "BRANCH", rt_val_int(262144));
        nm_set(mon, "events", rt_val_obj(evs));
        nm_set(mon, "DEBUGGER_ID", rt_val_int(0));
        nm_set(mon, "COVERAGE_ID", rt_val_int(1));
        nm_set(mon, "PROFILER_ID", rt_val_int(2));
        nm_set(mon, "OPTIMIZER_ID", rt_val_int(5));
        nm_set(mon, "DISABLE", rt_val_obj(rt_obj_new(&rt_type_object, sizeof(rt_obj))));
        nm_set(mon, "MISSING", rt_val_obj(rt_obj_new(&rt_type_object, sizeof(rt_obj))));
        nm_set(mon, "get_tool", sys_func_val(&sysmonf_get_tool));
        nm_set(mon, "use_tool_id", sys_func_val(&sysmonf_use_tool_id));
        nm_set(mon, "clear_tool_id", sys_func_val(&sysmonf_clear_tool_id));
        nm_set(mon, "free_tool_id", sys_func_val(&sysmonf_free_tool_id));
        nm_set(mon, "get_events", sys_func_val(&sysmonf_get_events));
        nm_set(mon, "set_events", sys_func_val(&sysmonf_set_events));
        nm_set(mon, "get_local_events", sys_func_val(&sysmonf_get_local_events));
        nm_set(mon, "set_local_events", sys_func_val(&sysmonf_set_local_events));
        nm_set(mon, "register_callback", sys_func_val(&sysmonf_register_callback));
        nm_set(mon, "restart_events", sys_func_val(&sysmonf_restart_events));
        nm_set(m, "monitoring", monv);
    }
    if (rt_io_std_stream_hook) {
        rt_val s0 = rt_io_std_stream_hook(0);
        rt_val s1 = rt_io_std_stream_hook(1);
        rt_val s2 = rt_io_std_stream_hook(2);
        nm_set(m, "stdin", s0);
        nm_set(m, "stdout", s1);
        nm_set(m, "stderr", s2);
        nm_set(m, "__stdin__", s0);
        nm_set(m, "__stdout__", s1);
        nm_set(m, "__stderr__", s2);
    }
}

void rt_reg_mod_sys(void) { rt_native_register("sys", nm_build_sys); }
