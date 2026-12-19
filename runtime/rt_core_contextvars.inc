/* canopy runtime: native core `_contextvars` (C in CPython: Modules/_contextvarsmodule.c).
 * Included by rt_core_contextvars.c (and rt.c amalgamation). Decoupled via rt_reg_mod__contextvars() so
 * programs that never import _contextvars / contextvars / warnings link zero bytes of this unit.
 * Plain ISO C11 only. */

typedef struct rt_ctx_obj {
    rt_obj hdr;
    rt_dict *data;
    int entered;
} rt_ctx_obj;

typedef struct rt_cvar_obj {
    rt_obj hdr;
    rt_str name;
    rt_val default_val;
    int has_default;
} rt_cvar_obj;

typedef struct rt_tok_obj {
    rt_obj hdr;
    rt_ctx_obj *ctx;
    rt_val var;
    rt_val old_val;
    int used;
} rt_tok_obj;

static rt_class cv_context_class;
static rt_class cv_var_class;
static rt_class cv_token_class;
static rt_class cv_missing_class;
static int cv_classes_ready;

static rt_val cv_missing_val;
static int cv_roots_registered;

static void cv_ensure_roots(void)
{
    if (cv_roots_registered) return;
    cv_roots_registered = 1;
    rt_gc_add_root(&cv_missing_val, sizeof cv_missing_val);
}

static rt_ctx_obj *cv_new_context(rt_dict *from)
{
    rt_ctx_obj *c = (rt_ctx_obj *)rt_obj_new(&cv_context_class, sizeof(rt_ctx_obj));
    c->data = rt_dict_new();
    c->entered = 0;
    if (from) {
        for (int64_t i = 0; i < from->nent; i++) {
            if (!rt_val_is_dummy(from->ent[i].key)) {
                rt_dict_set(c->data, from->ent[i].key, from->ent[i].value);
            }
        }
    }
    return c;
}

static rt_ctx_obj *cv_ensure_current(void)
{
    cv_ensure_roots();
    rt_thread_state *ts = rt_tls_get();
    if (!rt_val_is_obj(ts->ctx_current)) {
        rt_ctx_obj *c = cv_new_context(NULL);
        ts->ctx_current = rt_val_obj(&c->hdr);
    }
    return (rt_ctx_obj *)rt_val_obj_ptr(ts->ctx_current);
}

static rt_val cv_missing_repr(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    return rt_val_str(make_str("<Token.MISSING>", 15));
}

/* ---------- ContextVar ---------- */

static rt_cvar_obj *cvar_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &cv_var_class))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a '_contextvars.ContextVar' object", meth);
    return (rt_cvar_obj *)rt_val_obj_ptr(a[0]);
}

static rt_str cvar_format_repr(const rt_cvar_obj *v)
{
    char buf[256];
    const char *nm = v->name.p ? v->name.p : "";
    int nlen = (int)v->name.len;
    int len;
    if (v->has_default) {
        rt_str dr = rt_val_repr(v->default_val);
        len = snprintf(buf, sizeof buf, "<ContextVar name='%.*s' default=%.*s at %p>",
            nlen, nm, (int)dr.len, dr.p ? dr.p : "", (const void *)v);
    } else {
        len = snprintf(buf, sizeof buf, "<ContextVar name='%.*s' at %p>", nlen, nm, (const void *)v);
    }
    if (len < 0) len = 0;
    if ((size_t)len >= sizeof buf) len = (int)(sizeof buf - 1);
    return make_str(buf, (size_t)len);
}

static rt_val cvar_init(rt_val *a, int64_t n)
{
    /* rt_sig: self, name, *, default=<RT_T_DUMMY> */
    (void)n;
    rt_cvar_obj *v = cvar_self(a, 1, "__init__");
    if (!rt_val_is_str(a[1]))
        rt_fail("TypeError", "context variable name must be a str");
    v->name = *rt_val_str_ptr(a[1]);
    if (!rt_val_is_dummy(a[2])) {
        v->default_val = a[2];
        v->has_default = 1;
    } else {
        v->default_val = rt_val_none();
        v->has_default = 0;
    }
    rt_raw_setattr(a[0], rt_name_c("name"), a[1]);
    return rt_val_none();
}

static rt_val cvar_get(rt_val *a, int64_t n)
{
    rt_cvar_obj *v = cvar_self(a, n, "get");
    if (n > 2) rt_fail_fmt("TypeError", "get() takes at most 1 argument (%lld given)", (long long)(n - 1));
    rt_ctx_obj *ctx = cv_ensure_current();
    rt_val found;
    if (rt_dict_lookup(ctx->data, a[0], &found)) return found;
    if (n == 2) return a[1];
    if (v->has_default) return v->default_val;
    rt_str r = cvar_format_repr(v);
    rt_fail("LookupError", r.p ? r.p : "");
}

static rt_val cvar_set(rt_val *a, int64_t n)
{
    (void)cvar_self(a, n, "set");
    if (n != 2) rt_fail_fmt("TypeError", "set() takes exactly one argument (%lld given)", (long long)(n - 1));
    rt_ctx_obj *ctx = cv_ensure_current();
    rt_val old_v;
    if (!rt_dict_lookup(ctx->data, a[0], &old_v)) old_v = cv_missing_val;
    rt_dict_set(ctx->data, a[0], a[1]);
    rt_tok_obj *tok = (rt_tok_obj *)rt_obj_new(&cv_token_class, sizeof(rt_tok_obj));
    tok->ctx = ctx;
    tok->var = a[0];
    tok->old_val = old_v;
    tok->used = 0;
    rt_val tv = rt_val_obj(&tok->hdr);
    rt_raw_setattr(tv, rt_name_c("var"), a[0]);
    rt_raw_setattr(tv, rt_name_c("old_value"), old_v);
    return tv;
}

static rt_str tok_format_repr(const rt_tok_obj *tok)
{
    char buf[320];
    rt_str vr = (rt_val_is_obj(tok->var) && rt_class_is_subclass(rt_val_obj_ptr(tok->var)->cls, &cv_var_class))
        ? cvar_format_repr((const rt_cvar_obj *)rt_val_obj_ptr(tok->var))
        : rt_val_repr(tok->var);
    int len = snprintf(buf, sizeof buf, "<Token%s var=%.*s at %p>",
        tok->used ? " used" : "", (int)vr.len, vr.p ? vr.p : "", (const void *)tok);
    if (len < 0) len = 0;
    if ((size_t)len >= sizeof buf) len = (int)(sizeof buf - 1);
    return make_str(buf, (size_t)len);
}

static rt_val cvar_reset(rt_val *a, int64_t n)
{
    (void)cvar_self(a, n, "reset");
    if (n != 2) rt_fail_fmt("TypeError", "reset() takes exactly one argument (%lld given)", (long long)(n - 1));
    if (!rt_val_is_obj(a[1]) || !rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &cv_token_class))
        rt_fail_fmt("TypeError", "expected an instance of Token, got %s", tag_name(a[1]));
    rt_tok_obj *tok = (rt_tok_obj *)rt_val_obj_ptr(a[1]);
    if (tok->used) {
        rt_str tr = tok_format_repr(tok);
        rt_fail_fmt("RuntimeError", "%.*s has already been used once", (int)tr.len, tr.p ? tr.p : "");
    }
    if (!rt_val_is(tok->var, a[0])) {
        rt_str tr = tok_format_repr(tok);
        rt_fail_fmt("ValueError", "%.*s was created by a different ContextVar", (int)tr.len, tr.p ? tr.p : "");
    }
    rt_ctx_obj *ctx = cv_ensure_current();
    if (tok->ctx != ctx) {
        rt_str tr = tok_format_repr(tok);
        rt_fail_fmt("ValueError", "%.*s was created in a different Context", (int)tr.len, tr.p ? tr.p : "");
    }
    tok->used = 1;
    if (rt_val_is(tok->old_val, cv_missing_val)) {
        if (rt_dict_has(ctx->data, a[0])) rt_dict_delete(ctx->data, a[0]);
    } else {
        rt_dict_set(ctx->data, a[0], tok->old_val);
    }
    return rt_val_none();
}

static rt_val cvar_repr(rt_val *a, int64_t n)
{
    rt_cvar_obj *v = cvar_self(a, n, "__repr__");
    return rt_val_str(cvar_format_repr(v));
}

/* ---------- Token ---------- */

static rt_val tok_construct(rt_val *a, int64_t n)
{
    (void)a;
    (void)n;
    rt_fail("RuntimeError", "Tokens can only be created by ContextVars");
}

static rt_val tok_repr(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &cv_token_class))
        rt_fail("TypeError", "descriptor '__repr__' requires a '_contextvars.Token' object");
    return rt_val_str(tok_format_repr((const rt_tok_obj *)rt_val_obj_ptr(a[0])));
}

/* ---------- Context ---------- */

static rt_ctx_obj *ctx_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &cv_context_class))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a '_contextvars.Context' object", meth);
    return (rt_ctx_obj *)rt_val_obj_ptr(a[0]);
}

static void ctx_check_key(rt_val k)
{
    if (!rt_val_is_obj(k) || !rt_class_is_subclass(rt_val_obj_ptr(k)->cls, &cv_var_class)) {
        rt_str kr = rt_val_repr(k);
        rt_fail_fmt("TypeError", "a ContextVar key was expected, got %.*s", (int)kr.len, kr.p ? kr.p : "");
    }
}

static rt_val ctx_init(rt_val *a, int64_t n)
{
    rt_ctx_obj *c = ctx_self(a, n, "__init__");
    if (n != 1) rt_fail_fmt("TypeError", "Context() takes no arguments (%lld given)", (long long)(n - 1));
    c->data = rt_dict_new();
    c->entered = 0;
    return rt_val_none();
}

static rt_val ctx_run(rt_val *a, int64_t n)
{
    /* rt_sig: self, callable, *args, **kwargs */
    (void)n;
    rt_ctx_obj *c = ctx_self(a, 1, "run");
    if (c->entered) {
        char buf[128];
        snprintf(buf, sizeof buf, "cannot enter context: <_contextvars.Context object at %p> is already entered", (void *)c);
        rt_fail("RuntimeError", buf);
    }
    rt_val fn = a[1];
    rt_val pos_t = a[2];
    rt_val kw_d = a[3];
    rt_list *pos = rt_list_new();
    if (rt_val_is_tuple(pos_t)) {
        for (int64_t i = 0; i < rt_val_tuple_ptr(pos_t)->len; i++) rt_list_append(pos, rt_val_tuple_ptr(pos_t)->items[i]);
    }
    rt_ctx_obj *prev = cv_ensure_current();
    c->entered = 1;
    rt_tls_get()->ctx_current = rt_val_obj(&c->hdr);
    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        rt_val res = rt_call_ex(fn, pos, rt_val_is_dict(kw_d) ? rt_val_dict_ptr(kw_d) : NULL);
        rt_try_pop(&t);
        c->entered = 0;
        rt_tls_get()->ctx_current = rt_val_obj(&prev->hdr);
        return res;
    } else {
        rt_val exc = rt_try_caught(&t);
        c->entered = 0;
        rt_tls_get()->ctx_current = rt_val_obj(&prev->hdr);
        rt_raise_again(exc);
    }
}

static rt_val ctx_copy(rt_val *a, int64_t n)
{
    rt_ctx_obj *c = ctx_self(a, n, "copy");
    if (n != 1) rt_fail_fmt("TypeError", "copy() takes no arguments (%lld given)", (long long)(n - 1));
    return rt_val_obj(&cv_new_context(c->data)->hdr);
}

static rt_val ctx_get(rt_val *a, int64_t n)
{
    rt_ctx_obj *c = ctx_self(a, n, "get");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "get expected at least 1 argument, got %lld", (long long)(n - 1));
    ctx_check_key(a[1]);
    rt_val out;
    if (rt_dict_lookup(c->data, a[1], &out)) return out;
    return n == 3 ? a[2] : rt_val_none();
}

static rt_val ctx_getitem(rt_val *a, int64_t n)
{
    rt_ctx_obj *c = ctx_self(a, n, "__getitem__");
    if (n != 2) rt_fail("TypeError", "__getitem__() takes exactly one argument");
    ctx_check_key(a[1]);
    return rt_dict_get(c->data, a[1]);
}

static rt_val ctx_contains(rt_val *a, int64_t n)
{
    rt_ctx_obj *c = ctx_self(a, n, "__contains__");
    if (n != 2) rt_fail("TypeError", "__contains__() takes exactly one argument");
    ctx_check_key(a[1]);
    return rt_val_bool(rt_dict_has(c->data, a[1]));
}

static rt_val ctx_len(rt_val *a, int64_t n)
{
    rt_ctx_obj *c = ctx_self(a, n, "__len__");
    return rt_val_int(c->data->len);
}

static rt_val ctx_iter(rt_val *a, int64_t n)
{
    rt_ctx_obj *c = ctx_self(a, n, "__iter__");
    return rt_iter_builtin(rt_dict_keys(c->data), 0, rt_val_none());
}

static rt_val ctx_keys(rt_val *a, int64_t n) { return rt_dict_keys(ctx_self(a, n, "keys")->data); }
static rt_val ctx_values(rt_val *a, int64_t n) { return rt_dict_values(ctx_self(a, n, "values")->data); }
static rt_val ctx_items(rt_val *a, int64_t n) { return rt_dict_items(ctx_self(a, n, "items")->data); }

static rt_val ctx_eq(rt_val *a, int64_t n)
{
    rt_ctx_obj *c = ctx_self(a, n, "__eq__");
    if (n != 2 || !rt_val_is_obj(a[1]) || !rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &cv_context_class))
        return rt_not_implemented();
    rt_ctx_obj *o = (rt_ctx_obj *)rt_val_obj_ptr(a[1]);
    return rt_val_bool(rt_val_eq(rt_val_dict(c->data), rt_val_dict(o->data)));
}

static rt_val ctx_repr(rt_val *a, int64_t n)
{
    rt_ctx_obj *c = ctx_self(a, n, "__repr__");
    char buf[96];
    int len = snprintf(buf, sizeof buf, "<_contextvars.Context object at %p>", (void *)c);
    return rt_val_str(make_str(buf, (size_t)len));
}

static rt_val cv_copy_context(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "copy_context() takes no arguments (%lld given)", (long long)n);
    rt_ctx_obj *cur = cv_ensure_current();
    return rt_val_obj(&cv_new_context(cur->data)->hdr);
}

/* ---------- Descriptors and module registration ---------- */

static const char *const cvar_init_pnames[] = { "self", "name", "default" };
static const uint8_t cvar_init_kwhasdef[] = { 1 };
static const rt_sig cvar_init_sig = { .nposonly = 2, .nkwonly = 1, .kwhasdef = cvar_init_kwhasdef };
static rt_func cvf_var_init = {
    .fn = cvar_init, .name = "ContextVar.__init__", .nparams = 2, .ndefaults = 0, .defaults = NULL,
    .pnames = cvar_init_pnames, .sig = &cvar_init_sig,
};

static const char *const ctx_run_pnames[] = { "self", "callable" };
static const rt_sig ctx_run_sig = { .nposonly = 2, .nkwonly = 0, .varargs = 1, .varkw = 1 };
static rt_func cvf_ctx_run = {
    .fn = ctx_run, .name = "Context.run", .nparams = 2, .ndefaults = 0, .defaults = NULL,
    .pnames = ctx_run_pnames, .sig = &ctx_run_sig,
};

SYS_FUNC(cvf_missing_repr, cv_missing_repr, "__repr__");
SYS_FUNC(cvf_var_get, cvar_get, "ContextVar.get");
SYS_FUNC(cvf_var_set, cvar_set, "ContextVar.set");
SYS_FUNC(cvf_var_reset, cvar_reset, "ContextVar.reset");
SYS_FUNC(cvf_var_repr, cvar_repr, "ContextVar.__repr__");
SYS_FUNC(cvf_tok_repr, tok_repr, "Token.__repr__");
SYS_FUNC(cvf_ctx_init, ctx_init, "Context.__init__");
SYS_FUNC(cvf_ctx_copy, ctx_copy, "Context.copy");
SYS_FUNC(cvf_ctx_get, ctx_get, "Context.get");
SYS_FUNC(cvf_ctx_getitem, ctx_getitem, "Context.__getitem__");
SYS_FUNC(cvf_ctx_contains, ctx_contains, "Context.__contains__");
SYS_FUNC(cvf_ctx_len, ctx_len, "Context.__len__");
SYS_FUNC(cvf_ctx_iter, ctx_iter, "Context.__iter__");
SYS_FUNC(cvf_ctx_keys, ctx_keys, "Context.keys");
SYS_FUNC(cvf_ctx_values, ctx_values, "Context.values");
SYS_FUNC(cvf_ctx_items, ctx_items, "Context.items");
SYS_FUNC(cvf_ctx_eq, ctx_eq, "Context.__eq__");
SYS_FUNC(cvf_ctx_repr, ctx_repr, "Context.__repr__");
SYS_FUNC(cvf_copy_context, cv_copy_context, "copy_context");

static rt_slot cv_missing_slots[] = { IOS("__repr__", cvf_missing_repr) };
static rt_class cv_missing_class = {
    .name = "Token.MISSING", .slots = cv_missing_slots,
    .nslots = (int32_t)(sizeof cv_missing_slots / sizeof cv_missing_slots[0]), .size = sizeof(rt_obj),
};

static rt_slot cv_var_slots[] = {
    IOS("__init__", cvf_var_init), IOS("get", cvf_var_get), IOS("set", cvf_var_set),
    IOS("reset", cvf_var_reset), IOS("__repr__", cvf_var_repr),
};
static rt_class cv_var_class = {
    .name = "ContextVar", .slots = cv_var_slots,
    .nslots = (int32_t)(sizeof cv_var_slots / sizeof cv_var_slots[0]), .size = sizeof(rt_cvar_obj),
};

static rt_slot cv_tok_slots[] = { IOS("__repr__", cvf_tok_repr) };
static rt_cattr cv_tok_cattrs[] = { RT_CATTR("MISSING") };
static rt_class cv_token_class = {
    .name = "Token", .slots = cv_tok_slots,
    .nslots = (int32_t)(sizeof cv_tok_slots / sizeof cv_tok_slots[0]),
    .cattrs = cv_tok_cattrs, .ncattrs = 1,
    .size = sizeof(rt_tok_obj), .construct = tok_construct,
};

static rt_slot cv_ctx_slots[] = {
    IOS("__init__", cvf_ctx_init), IOS("run", cvf_ctx_run), IOS("copy", cvf_ctx_copy),
    IOS("get", cvf_ctx_get), IOS("__getitem__", cvf_ctx_getitem), IOS("__contains__", cvf_ctx_contains),
    IOS("__len__", cvf_ctx_len), IOS("__iter__", cvf_ctx_iter),
    IOS("keys", cvf_ctx_keys), IOS("values", cvf_ctx_values), IOS("items", cvf_ctx_items),
    IOS("__eq__", cvf_ctx_eq), IOS("__repr__", cvf_ctx_repr),
};
static rt_class cv_context_class = {
    .name = "Context", .slots = cv_ctx_slots,
    .nslots = (int32_t)(sizeof cv_ctx_slots / sizeof cv_ctx_slots[0]), .size = sizeof(rt_ctx_obj),
};

static void cv_init_classes(void)
{
    if (cv_classes_ready) return;
    cv_classes_ready = 1;
    cv_ensure_roots();
    rt_class_init(&cv_missing_class);
    cv_missing_val = rt_val_obj(rt_obj_new(&cv_missing_class, sizeof(rt_obj)));
    cv_tok_cattrs[0].value = cv_missing_val;
    cv_tok_cattrs[0].present = 1;
    rt_class_init(&cv_var_class);
    rt_class_init(&cv_token_class);
    rt_class_init(&cv_context_class);
}

static void nm_build_contextvars(rt_obj *m)
{
    cv_init_classes();
    nm_set(m, "ContextVar", rt_val_class(&cv_var_class));
    nm_set(m, "Context", rt_val_class(&cv_context_class));
    nm_set(m, "Token", rt_val_class(&cv_token_class));
    nm_set(m, "copy_context", sys_func_val(&cvf_copy_context));
}

void rt_reg_mod__contextvars(void) { rt_native_register("_contextvars", nm_build_contextvars); }
