/* canopy runtime: the native core `_operator` (docs/DESIGN.md, "Native cores"). Included by rt.c after rt_core_abc.inc.
 *
 * `_operator` is C in CPython (Modules/_operator.c) and Lib/operator.py takes its names from it (`from _operator import *`), keeping its own
 * Python definitions for the rest. This core has `index` only, written after _operator_index_impl (PyNumber_Index): an int or a bool is returned as
 * it is, an object goes through its `__index__`, anything else is `TypeError: 'T' object cannot be interpreted as an integer` (random.py's
 * randrange(1.0, 5) depends on this text; Lib/operator.py's own `index` would give an AttributeError). */

static rt_val opx_index(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "index() takes exactly one argument (%lld given)", (long long)n);
    rt_val v = a[0], out;
    if (rt_val_is_bool(v)) return rt_val_int(rt_val_i48(v));   /* PyNumber_Index gives an exact int */
    if (rt_val_is_int(v) || rt_val_is_big(v)) return v;
    if (rt_obj_try_index(v, &out)) {
        return rt_val_is_bool(out) ? rt_val_int(rt_val_i48(out)) : out;
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
    return rt_val_none();
}

static rt_val opx_add(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "add expected 2 arguments, got %lld", (long long)n);
    return rt_val_add(a[0], a[1]);
}

static rt_func opxf_index = { .fn = opx_index, .name = "index", .nparams = -1, .has_env = RT_FUNC_NOBIND };
static rt_func opxf_add = { .fn = opx_add, .name = "add", .nparams = -1, .has_env = RT_FUNC_NOBIND };

static void nm_build__operator(rt_obj *m)
{
    static const char doc[] = "Operator interface.\n\nThis module exports a set of functions implemented in C corresponding\nto the intrinsic operators of Python.  For example, operator.add(x, y)\nis equivalent to the expression x+y.  The function names are those\nused for special methods; variants without leading and trailing\n'__' are also provided for convenience.";
    nm_set(m, "__doc__", rt_val_str((rt_str){ doc, (int64_t)(sizeof doc - 1) }));
    nm_set(m, "index", sys_func_val(&opxf_index));
    nm_set(m, "add", sys_func_val(&opxf_add));
}

void rt_reg_mod__operator(void) { rt_native_register("_operator", nm_build__operator); }
