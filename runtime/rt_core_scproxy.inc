/* canopy runtime: native core `_scproxy` (macOS SystemConfiguration proxy lookup for Lib/urllib/request.py).
 * Included by rt_core_scproxy.c (and rt.c amalgamation). Decoupled via rt_reg_mod__scproxy() so
 * programs that never import _scproxy / urllib.request link zero bytes of this unit.
 * Plain ISO C11, zero external framework dependencies. */

static rt_val scproxy_get_proxy_settings(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail("TypeError", "_get_proxy_settings() takes no arguments");
    rt_dict *d = rt_dict_new();
    dict_set_raw(d, sys_cstr("exclude_simple"), rt_val_bool(false));
    rt_tuple *ex = rt_tuple_new(2);
    ex->items[0] = sys_cstr("*.local");
    ex->items[1] = sys_cstr("169.254/16");
    dict_set_raw(d, sys_cstr("exceptions"), rt_val_tuple(ex));
    return rt_val_dict(d);
}

static rt_val scproxy_get_proxies(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail("TypeError", "_get_proxies() takes no arguments");
    return rt_val_dict(rt_dict_new());
}

SYS_FUNC(scproxy_f_settings, scproxy_get_proxy_settings, "_scproxy._get_proxy_settings");
SYS_FUNC(scproxy_f_proxies, scproxy_get_proxies, "_scproxy._get_proxies");

static void nm_build__scproxy(rt_obj *m)
{
    nm_set(m, "_get_proxy_settings", sys_func_val(&scproxy_f_settings));
    nm_set(m, "_get_proxies", sys_func_val(&scproxy_f_proxies));
}

void rt_reg_mod__scproxy(void) { rt_native_register("_scproxy", nm_build__scproxy); }
