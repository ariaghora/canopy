/* canopy runtime: the registry of native cores, the modules that are C in CPython (docs/DESIGN.md, "Native cores").  Included by rt.c
 * after rt_math.inc; the rt_core_*.inc files that follow define the nm_build_* functions listed in native_mods.
 *
 * A native module is an instance of the class `module` whose attributes live in the instance table (the same table `m.x = v` writes), so
 * getattr / setattr / hasattr work on it like on any object.  The compiler turns `import m` of a native core into rt_native_module("m")
 * and `m.name` into rt_native_attr("m", "name"); `from m import a` is `a = m.a`. */

void nm_set(rt_obj *m, const char *attr, rt_val v)
{
    if (rt_val_is_func(v) && m && m->cls && (m->cls->ready & RT_CLS_MODULE))
        rt_val_func_ptr(v)->has_env |= RT_FUNC_NOBIND;
    rt_obj_extra_put(m, rt_name_c(attr), v);
}

static rt_val nm_repr(rt_val *a, int64_t n)
{
    (void)n;
    rt_val nm;
    if (rt_val_is_obj(a[0]) && rt_obj_extra_get(rt_val_obj_ptr(a[0]), rt_name_c("__name__"), &nm) && rt_val_is_str(nm)) {
        rt_str s = rt_str_concat(RT_STR("<module '"), *rt_val_str_ptr(nm));
        return rt_val_str(rt_str_concat(s, RT_STR("'>")));
    }
    return rt_val_str(RT_STR("<module '?'>"));
}
static rt_func nm_f_repr = { .fn = nm_repr, .name = "module.__repr__", .nparams = -1 };
static rt_val nm_init(rt_val *a, int64_t n)
{
    (void)n;
    if (!rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &rt_native_module_class))
        rt_fail("TypeError", "descriptor '__init__' requires a 'module' object");
    if (!rt_val_is_str(a[1]))
        rt_fail_fmt("TypeError", "module.__init__() argument 'name' must be str, not %s", tag_name(a[1]));
    rt_obj *m = rt_val_obj_ptr(a[0]);
    nm_set(m, "__name__", a[1]);
    nm_set(m, "__doc__", a[2]);
    nm_set(m, "__package__", rt_val_none());
    nm_set(m, "__loader__", rt_val_none());
    nm_set(m, "__spec__", rt_val_none());
    return rt_val_none();
}
static const char *const nm_init_pnames[] = { "self", "name", "doc" };
static rt_val nm_init_defaults[] = { RT_VAL_NONE_INIT };
static rt_func nm_f_init = { .fn = nm_init, .name = "module.__init__", .nparams = 3, .ndefaults = 1, .defaults = nm_init_defaults, .pnames = nm_init_pnames };
static rt_slot nm_slots[] = {
    RT_SLOT_FN("__init__", nm_f_init),
    RT_SLOT_FN("__repr__", nm_f_repr),
};

rt_class rt_native_module_class = { .name = "module", .slots = nm_slots, .nslots = 2, .size = sizeof(rt_obj), .ready = RT_CLS_BUILTIN | RT_CLS_MODULE };

static rt_dict *sys_modules_dict;

rt_dict *rt_sys_modules(void)
{
    if (!sys_modules_dict) {
        sys_modules_dict = rt_dict_new();
        rt_gc_add_root(&sys_modules_dict, sizeof sys_modules_dict);
    }
    return sys_modules_dict;
}

rt_val rt_mod_new(rt_str name)
{
    rt_obj *m = rt_obj_new(&rt_native_module_class, sizeof(rt_obj));
    nm_set(m, "__name__", rt_val_str(name));
    nm_set(m, "__doc__", rt_val_none());
    nm_set(m, "__package__", rt_val_none());
    nm_set(m, "__loader__", rt_val_none());
    nm_set(m, "__spec__", rt_val_none());
    return rt_val_obj(m);
}

rt_val rt_mod_register(rt_str name)
{
    rt_dict *mods = rt_sys_modules();
    rt_val key = rt_val_str(name), existing;
    if (rt_dict_lookup(mods, key, &existing)) return existing;
    rt_val m = rt_mod_new(name);
    rt_dict_set(mods, key, m);
    return m;
}

static rt_val mod_reader_files(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0])) rt_fail("TypeError", "files() requires a reader object");
    rt_val dir = rt_val_none();
    if (!rt_obj_extra_get(rt_val_obj_ptr(a[0]), rt_name_c("_dir"), &dir) || !rt_val_is_str(dir))
        rt_fail("FileNotFoundError", "resource directory not available");
    rt_dict *mods = rt_sys_modules();
    rt_val pmod;
    if (!rt_dict_lookup(mods, rt_val_str(RT_STR("pathlib")), &pmod)) {
        if (!rt_mod_run_lazy(RT_STR("pathlib"), &pmod))
            rt_fail("ImportError", "pathlib is not available for importlib.resources");
    }
    rt_val path_cls = rt_val_getattr(pmod, rt_name_c("Path"));
    return rt_val_call(path_cls, &dir, 1);
}

static rt_val mod_reader_resource_path(rt_val *a, int64_t n)
{
    if (n < 2) rt_fail("TypeError", "resource_path() missing required argument 'resource'");
    rt_val base = mod_reader_files(a, 1);
    rt_val jp = rt_val_getattr(base, rt_name_c("joinpath"));
    rt_val joined = rt_val_call(jp, &a[1], 1);
    return rt_val_str(rt_val_to_str(joined));
}

static rt_func mod_reader_f_files = { .fn = mod_reader_files, .name = "FileReader.files", .nparams = 1 };
static rt_func mod_reader_f_rpath = { .fn = mod_reader_resource_path, .name = "FileReader.resource_path", .nparams = 2 };
static rt_slot mod_reader_slots[] = {
    RT_SLOT_FN("files", mod_reader_f_files),
    RT_SLOT_FN("resource_path", mod_reader_f_rpath),
};
static rt_class rt_mod_reader_class = { .name = "FileReader", .slots = mod_reader_slots, .nslots = 2, .size = sizeof(rt_obj), .ready = RT_CLS_BUILTIN };

static rt_val mod_loader_get_resource_reader(rt_val *a, int64_t n)
{
    (void)n;
    if (n < 1 || !rt_val_is_obj(a[0])) return rt_val_none();
    rt_obj *ldr = rt_val_obj_ptr(a[0]);
    rt_val pdir = rt_val_none();
    if (!rt_obj_extra_get(ldr, rt_name_c("_pkg_dir"), &pdir) || !rt_val_is_str(pdir) || rt_val_str_ptr(pdir)->len == 0)
        return rt_val_none();
    rt_dict *mods = rt_sys_modules();
    rt_val rmod;
    if (rt_dict_lookup(mods, rt_val_str(RT_STR("importlib.resources.readers")), &rmod)) {
        rt_val miss = rt_val_dummy();
        rt_val fcls = rt_val_getattr_default(rmod, rt_name_c("FileReader"), miss);
        if (!rt_val_is_dummy(fcls)) return rt_val_call(fcls, &a[0], 1);
    }
    rt_obj *rd = rt_obj_new(&rt_mod_reader_class, sizeof(rt_obj));
    nm_set(rd, "_dir", pdir);
    return rt_val_obj(rd);
}

static rt_func mod_loader_f_grr = { .fn = mod_loader_get_resource_reader, .name = "SourceFileLoader.get_resource_reader", .nparams = 2 };
static rt_slot mod_loader_slots[] = {
    RT_SLOT_FN("get_resource_reader", mod_loader_f_grr),
};
static rt_class rt_mod_loader_class = { .name = "SourceFileLoader", .slots = mod_loader_slots, .nslots = 1, .size = sizeof(rt_obj), .ready = RT_CLS_BUILTIN };
static rt_class rt_mod_spec_class = { .name = "ModuleSpec", .size = sizeof(rt_obj), .ready = RT_CLS_BUILTIN };

rt_val rt_mod_register_meta(rt_str name, rt_str origin, rt_str pkg_dir, rt_str pkg_name)
{
    rt_val mv = rt_mod_register(name);
    if (!rt_val_is_obj(mv)) return mv;
    rt_obj *m = rt_val_obj_ptr(mv);
    if (origin.len > 0) nm_set(m, "__file__", rt_val_str(origin));
    rt_val locs = rt_val_none();
    if (pkg_dir.len > 0) {
        rt_list *pl = rt_list_new_cap(1);
        rt_list_append(pl, rt_val_str(pkg_dir));
        locs = rt_val_list(pl);
        nm_set(m, "__path__", locs);
    }
    nm_set(m, "__package__", rt_val_str(pkg_name));
    rt_val cur_spec = rt_val_none();
    if (!rt_obj_extra_get(m, rt_name_c("__spec__"), &cur_spec) || rt_val_is_none(cur_spec)) {
        rt_obj *ldr = rt_obj_new(&rt_mod_loader_class, sizeof(rt_obj));
        nm_set(ldr, "name", rt_val_str(name));
        nm_set(ldr, "path", origin.len > 0 ? rt_val_str(origin) : rt_val_str(pkg_dir));
        if (pkg_dir.len > 0) nm_set(ldr, "_pkg_dir", rt_val_str(pkg_dir));
        rt_obj *spec = rt_obj_new(&rt_mod_spec_class, sizeof(rt_obj));
        nm_set(spec, "name", rt_val_str(name));
        nm_set(spec, "origin", origin.len > 0 ? rt_val_str(origin) : rt_val_none());
        nm_set(spec, "has_location", rt_val_bool(origin.len > 0));
        nm_set(spec, "parent", rt_val_str(pkg_name));
        nm_set(spec, "submodule_search_locations", locs);
        nm_set(spec, "loader", rt_val_obj(ldr));
        nm_set(m, "__loader__", rt_val_obj(ldr));
        nm_set(m, "__spec__", rt_val_obj(spec));
    }
    return mv;
}

typedef struct { rt_str name; void (*init_fn)(void); } lazy_mod_ent;
static lazy_mod_ent *lazy_mods;
static size_t lazy_mod_count;
static size_t lazy_mod_cap;

void rt_mod_register_lazy(rt_str name, void (*init_fn)(void))
{
    if (!init_fn) return;
    if (lazy_mod_count >= lazy_mod_cap) {
        size_t ncap = lazy_mod_cap ? lazy_mod_cap * 2 : 64;
        lazy_mod_ent *nl = (lazy_mod_ent *)realloc(lazy_mods, ncap * sizeof *nl);
        if (!nl) rt_fail("MemoryError", "");
        lazy_mods = nl;
        lazy_mod_cap = ncap;
    }
    lazy_mods[lazy_mod_count].name = name;
    lazy_mods[lazy_mod_count].init_fn = init_fn;
    lazy_mod_count++;
}

void rt_mod_register_batch(const rt_mod_reg_desc *mods, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        rt_str s = { mods[i].name, (int64_t)strlen(mods[i].name) };
        if (mods[i].init_fn) rt_mod_register_lazy(s, mods[i].init_fn);
        else (void)rt_mod_register(s);
    }
}

void rt_mod_export_apply(rt_val m, const rt_mod_export *exps, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (exps[i].flag && !*exps[i].flag) continue;
        rt_val v;
        switch (exps[i].kind) {
        case 0: v = *(const rt_val *)exps[i].ptr; break;
        case 1: v = rt_val_list(*(rt_list *const *)exps[i].ptr); break;
        case 2: v = rt_val_dict(*(rt_dict *const *)exps[i].ptr); break;
        case 3: v = rt_val_tuple(*(rt_tuple *const *)exps[i].ptr); break;
        case 4: v = rt_val_str(*(const rt_str *)exps[i].ptr); break;
        case 5: v = rt_pint_to_val(*(const rt_pint *)exps[i].ptr); break;
        case 6: v = rt_val_float(*(const rt_float *)exps[i].ptr); break;
        case 7: v = rt_val_bool(*(const rt_bool *)exps[i].ptr); break;
        default: continue;
        }
        if (!rt_val_is_dummy(v)) rt_val_setattr(m, rt_name_c(exps[i].name), v);
    }
}

bool rt_mod_run_lazy(rt_str name, rt_val *out)
{
    for (size_t i = 0; i < lazy_mod_count; i++) {
        if (lazy_mods[i].name.len == name.len &&
            (name.len == 0 || memcmp(lazy_mods[i].name.p, name.p, (size_t)name.len) == 0)) {
            lazy_mods[i].init_fn();
            rt_dict *mods = rt_sys_modules();
            if (rt_dict_lookup(mods, rt_val_str(name), out)) return true;
            return false;
        }
    }
    return false;
}

typedef struct { const char *name; void (*build)(rt_obj *m); rt_val mod; int built; } native_mod;
#define RT_NATIVE_MOD_MAX 64
static native_mod native_mods[RT_NATIVE_MOD_MAX];
static size_t native_mod_count;
static bool native_mods_rooted;

void rt_native_register(const char *name, void (*build)(rt_obj *m))
{
    if (!native_mods_rooted) {
        native_mods_rooted = true;
        rt_gc_add_root(native_mods, sizeof native_mods);
    }
    for (size_t i = 0; i < native_mod_count; i++) {
        if (strcmp(native_mods[i].name, name) == 0) return;
    }
    if (native_mod_count < RT_NATIVE_MOD_MAX) {
        native_mods[native_mod_count].name = name;
        native_mods[native_mod_count].build = build;
        native_mods[native_mod_count].mod = rt_val_none();
        native_mods[native_mod_count].built = 0;
        native_mod_count++;
    }
}

rt_bool rt_native_module_exists(const char *name)
{
    for (size_t i = 0; i < native_mod_count; i++) if (strcmp(native_mods[i].name, name) == 0) return true;
    return false;
}

rt_val rt_native_module(const char *name)
{
    for (size_t i = 0; i < native_mod_count; i++) {
        native_mod *nm = &native_mods[i];
        if (strcmp(nm->name, name) != 0) continue;
        if (nm->built != 2) {
            int lk = rt_mt_is_active();
            if (lk) rt_obj_lock(nm);
            if (!nm->built) {
                rt_obj *m = rt_obj_new(&rt_native_module_class, sizeof(rt_obj));
                nm->mod = rt_val_obj(m);
                nm->built = 1;
                rt_val nms = rt_val_str((rt_str){ name, (int64_t)strlen(name) });
                nm_set(m, "__name__", nms);
                rt_dict_set(rt_sys_modules(), nms, nm->mod);
                nm->build(m);
                RT_ATOMIC_FENCE_REL();
                nm->built = 2;
            }
            if (lk) rt_obj_unlock(nm);
        } else if (rt_mt_is_active()) {
            RT_ATOMIC_FENCE_ACQ();
        }
        return nm->mod;
    }
    rt_fail_fmt("ModuleNotFoundError", "No module named '%s'", name);
}

rt_val rt_native_import_name(const char *module, const char *attr)
{
    rt_val mod = rt_native_module(module);
    rt_val out;
    if (!rt_obj_extra_get(rt_val_obj_ptr(mod), rt_name_c(attr), &out)) rt_fail_fmt("ImportError", "cannot import name '%s' from '%s' (unknown location)", attr, module);
    return out;
}

rt_val rt_native_import_star_name(const char *module, const char *attr)
{
    rt_val mod = rt_native_module(module);
    rt_val out;
    if (!rt_obj_extra_get(rt_val_obj_ptr(mod), rt_name_c(attr), &out)) return rt_val_dummy();
    return out;
}

rt_val rt_native_attr(const char *module, const char *attr)
{
    rt_val mod = rt_native_module(module);
    const rt_name *nm = rt_name_c(attr);
    rt_val out;
    if (rt_obj_extra_get(rt_val_obj_ptr(mod), nm, &out)) return out;
    if (nm->wk == RT_WK_DICT || nm->wk == RT_WK_CLASS || rt_val_hasattr(mod, nm))
        return rt_val_getattr(mod, nm);
    rt_fail_fmt("AttributeError", "module '%s' has no attribute '%s'", module, attr);
}

static const char *const bi_import_pnames[] = { "name", "globals", "locals", "fromlist", "level" };
static rt_val bi_import_defaults[4];
static bool bi_import_inited;

static rt_val bi_import_fn(rt_val *a, int64_t n)
{
    (void)n;
    if (!rt_val_is_str(a[0])) rt_fail("TypeError", "module name must be a string");
    rt_str name = *rt_val_str_ptr(a[0]);
    int64_t level = 0;
    if (rt_val_is_int(a[4])) level = rt_val_i48(a[4]);
    else if (rt_val_is_bool(a[4])) level = rt_val_bval(a[4]) ? 1 : 0;
    else rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(a[4]));
    if (level < 0) rt_fail("ValueError", "level must be >= 0");
    rt_str full = name;
    if (level > 0) {
        rt_val pkg = rt_val_none();
        if (rt_val_is_dict(a[1])) {
            if (!rt_dict_lookup(rt_val_dict_ptr(a[1]), rt_val_str(RT_STR("__package__")), &pkg) || !rt_val_is_str(pkg)) {
                rt_dict_lookup(rt_val_dict_ptr(a[1]), rt_val_str(RT_STR("__name__")), &pkg);
            }
        }
        if (!rt_val_is_str(pkg) || rt_val_str_ptr(pkg)->len == 0) {
            rt_fail("ImportError", "attempted relative import with no known parent package");
        }
        rt_str ps = *rt_val_str_ptr(pkg);
        int64_t end = ps.len;
        for (int64_t k = 1; k < level; k++) {
            int64_t dot = end - 1;
            while (dot >= 0 && ps.p[dot] != '.') dot--;
            if (dot < 0) rt_fail("ImportError", "attempted relative import beyond top-level package");
            end = dot;
        }
        rt_str base = { ps.p, end };
        if (name.len > 0) {
            full = rt_str_concat(rt_str_concat(base, RT_STR(".")), name);
        } else {
            full = base;
        }
    }
    rt_dict *mods = rt_sys_modules();
    rt_val mod;
    bool found = rt_dict_lookup(mods, rt_val_str(full), &mod);
    if (!found) {
        char *cstr = rt_alloc((size_t)full.len + 1);
        if (full.len > 0) memcpy(cstr, full.p, (size_t)full.len);
        cstr[full.len] = '\0';
        if (rt_native_module_exists(cstr)) {
            mod = rt_native_module(cstr);
            found = true;
        }
    }
    if (!found && rt_mod_run_lazy(full, &mod)) {
        found = true;
    }
    if (!found && rt_pybridge_ops && rt_pybridge_ops->try_import && rt_pybridge_ops->try_import(full, &mod)) {
        found = true;
    }
    if (!found && rt_dyn_import_hook && rt_dyn_import_hook(full, &mod)) {
        found = true;
    }
    if (!found) rt_fail_fmt("ModuleNotFoundError", "No module named '%.*s'", (int)full.len, full.p);
    if (rt_vtruthy(a[3])) return mod;
    int64_t dot = -1;
    for (int64_t i = 0; i < full.len; i++) {
        if (full.p[i] == '.') { dot = i; break; }
    }
    if (dot > 0) {
        rt_val top;
        if (rt_dict_lookup(mods, rt_val_str((rt_str){ full.p, dot }), &top)) return top;
    }
    return mod;
}

static rt_func bi_import_func = {
    .fn = bi_import_fn,
    .name = "__import__",
    .nparams = 5,
    .ndefaults = 4,
    .defaults = bi_import_defaults,
    .pnames = bi_import_pnames,
    .has_env = RT_FUNC_NOBIND,
};

rt_val rt_builtin_import_val(void)
{
    if (!bi_import_inited) {
        bi_import_inited = true;
        rt_gc_add_root(bi_import_defaults, sizeof bi_import_defaults);
        bi_import_defaults[0] = rt_val_none();
        bi_import_defaults[1] = rt_val_none();
        bi_import_defaults[2] = rt_val_tuple(rt_tuple_new(0));
        bi_import_defaults[3] = rt_val_int(0);
    }
    return rt_val_func(&bi_import_func);
}

rt_val rt_mod_global_get(const char *mod_name, const char *var_name)
{
    rt_dict *mods = rt_sys_modules();
    rt_val mod;
    if (rt_dict_lookup(mods, rt_val_str((rt_str){ mod_name, (int64_t)strlen(mod_name) }), &mod) && rt_val_is_obj(mod)) {
        rt_val out;
        if (rt_obj_extra_get(rt_val_obj_ptr(mod), rt_name_c(var_name), &out)) return out;
    }
    rt_fail_fmt("NameError", "name '%s' is not defined", var_name);
}

void rt_mod_star_copy(rt_val dst, rt_val src)
{
    rt_val miss = rt_val_dummy();
    rt_val all_v = rt_val_getattr_default(src, rt_name_c("__all__"), miss);
    if (!rt_val_is_dummy(all_v)) {
        rt_iter it = rt_val_iter(all_v);
        rt_val item;
        while (rt_iter_next(&it, &item)) {
            if (!rt_val_is_str(item)) {
                rt_fail("TypeError", "attribute name must be string");
            }
            const rt_name *nm = rt_name_of_val(item);
            rt_val val = rt_val_getattr(src, nm);
            rt_val_setattr(dst, nm, val);
        }
        return;
    }
    rt_val names = rt_f3_dir(&src, 1);
    rt_iter it = rt_val_iter(names);
    rt_val k;
    while (rt_iter_next(&it, &k)) {
        if (!rt_val_is_str(k)) continue;
        const rt_str *ks = rt_val_str_ptr(k);
        if (ks->len == 0 || ks->p[0] == '_') continue;
        const rt_name *nm = rt_name_of_val(k);
        rt_val val = rt_val_getattr_default(src, nm, miss);
        if (!rt_val_is_dummy(val)) {
            rt_val_setattr(dst, nm, val);
        }
    }
}

rt_val rt_mod_star_get(const rt_val *mods, int64_t nmods, const char *name)
{
    const rt_name *nm = rt_name_c(name);
    rt_val miss = rt_val_dummy();
    for (int64_t i = nmods - 1; i >= 0; i--) {
        rt_val v = rt_val_getattr_default(mods[i], nm, miss);
        if (!rt_val_is_dummy(v)) return v;
    }
    rt_fail_fmt("NameError", "name '%s' is not defined", name);
}
