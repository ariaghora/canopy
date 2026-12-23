package main

import "core:fmt"
import "core:os"
import "core:slice"
import "core:strings"

// Milestone 4 and F7 (docs/DESIGN.md M4 "Modules", "Road to the stdlib"): modules, packages and the Lib search path.
//
// Every module the program can reach is parsed (the main file's folder first, then CPython 3.15's Lib/), and its
// top-level statements are expanded in place at the import that runs it first, with module-level names mangled with a
// per-module prefix and `__name__` turned into a string literal. The result is one flat module for the checker and the
// emitter, so function and class types and specialisation work across modules exactly as locally.
//
// What decides where a module body goes (CPython runs it once, at the first import that executes; src/modules_dyn.odin):
//   * a module whose body is only definitions and constants (`ld_inert`) is hoisted to the start of the program;
//   * otherwise the body is expanded right there when the first import the loader meets is at a fixed place (an
//     unconditional top-level statement of the main module or of a module that itself runs in place), with its `def`s
//     and classes lifted in front of the enclosing top-level statement when the import is inside a block;
//   * otherwise (the first import is inside a reachable function, an `if`, a loop or an `except` block, or another
//     dynamic module) the body becomes `__canopy_init_m<N>()` with a started flag, and every import of it calls that
//     function (`ld_expand_dynamic`, `ld_visit_module`, `ld_visit_module_func`);
//   * an import of a module that CPython cannot find raises ModuleNotFoundError at run time (the statement becomes a
//     `raise`), and a C module without a native core raises it too when the import is inside a `try` that catches
//     ImportError in a CPython Lib or third-party module (the pure Python fallback runs), and is a compile error otherwise.
//     Compiled C extensions on disk (.so / .pyd) follow the same rule.

Ld_Export_Kind :: enum u8 {
	Func,
	Class,
	Global,
	Imported,
}

Ld_Export :: struct {
	kind:    Ld_Export_Kind,
	mangled: u32,
	order:   int, // index of the top-level statement of the module that binds the name (the circular import of a parent package)
}

Ld_Bind_Kind :: enum u8 {
	Alias, // the name is a module: `import a.b`, `import a.b as c`, `from p import sub`
	Attr, // `from m import n [as k]`: the name n of module `target`
	Star, // `from m import *`
	Native, // math, sys or typing: the checker knows these
	Pybridge, // opt-in --pybridge: C-extension module/package imported via rt_pybridge_import()
}

Ld_Bind :: struct {
	kind:   Ld_Bind_Kind,
	name:   u32, // the name the statement binds
	target: int, // module index (Alias, Attr, Star)
	attr:   u32, // Attr: the imported name; Native: the name taken from the native module (0 for `import math`)
	native: u32, // Native: interned name of the module
	alias:  u32, // Native: the `as` name as written (0 when absent)
	star:   bool, // Native: `from sys import *`
	from_star: bool, // Native: expanded from `from <native> import *` inside an imported module (skip OS-absent constants)
}

Ld_Site :: struct {
	mi:        int,
	func:      u32, // the Func_Def node that holds the statement (0 at module level)
	top:       int, // index of the top-level statement of the module that holds the statement
	direct:    bool, // a top-level statement of its module (not inside a block, not in a function)
	chain:     [dynamic]int, // the modules whose bodies the statement runs, outermost package first
	binds:     [dynamic]Ld_Bind,
	err_class: string, // when set the statement raises this exception (after binding what came before)
	err_text:  string,
	unbound:   [dynamic]u32, // the names a statement that failed to resolve would have bound
	lazy_deferred: bool, // PEP 810 lazy import of an uncompilable Lib module: defer ImportError until name is read
	ext_missing: int, // 1..len(EXT_RT_UNITS) when import failed due to a missing host external C library, 0 otherwise
}

Ld_Func :: struct {
	node:    u32,
	name:    u32,
	cls:     u32,
	mi:      int,
	top:     int,
	scanned: bool,
}

Ld_Ctx :: struct {
	mi:      int,
	func:    u32,
	cls:     u32,
	top:     int,
	depth:   int,
	guarded: bool, // inside a try body whose handlers catch ImportError
}

ld_helper_cache: map[u64]Ld_Globals_Helper // (module, function) -> the helper found there: `_globals = globals()` is replaced by `pass` once it is seen

Loaded_Module :: struct {
	name:         u32,
	name_text:    string,
	shown_name:   string, // the module's `__name__` when the module assigns it (_collections_abc.py: `__name__ = "collections.abc"`); "" = name_text
	path:         string,
	dir:          string, // the folder of the file; for a package its own folder, where submodules are searched
	pkg:          string, // __package__: the package a relative import starts from ("" for a top-level module)
	data:         []byte,
	root:         u32,
	node_start:   u32,
	node_end:     u32,
	base:         u32,
	prefix:       string,
	is_main:      bool,
	is_package:   bool,
	is_namespace: bool,
	ns_dirs:      [dynamic]string, // PEP 420 namespace package portions across search paths
	is_third_party: bool, // loaded from --path, PYTHONPATH, or site-packages (not script dir or CPython Lib/)
	ns_third_party: [dynamic]bool, // parallel to ns_dirs
	computed:     bool,
	computing:    bool,
	expanded:     bool,
	expanding:    bool,
	hoist:        bool,
	dyn:          bool, // the body is the function dyn_name, called by every import of the module (modules_dyn.odin)
	dyn_pending:  bool, // reserved by a function-level import; body expansion deferred until enclosing module finishes
	dyn_name:     u32,
	dyn_flag:     u32,
	has_all:      bool,
	all_bad:      bool,
	sync_mod_obj: bool, // populate sys.modules[name].__dict__ after module init when eval/exec is used
	parent:       int,
	replaced_by:  int, // module that replaced this one via `sys.modules[__name__] = other` (-1 if none)
	self_replaced: bool, // module assigns a custom object to `sys.modules[__name__]` (e.g. pygments.lexers _automodule)
	has_dyn_attrs: bool, // module dynamically adds/mutates attributes via setattr/delattr/globals()/star-import
	progress:     int,
	inert:        int, // 0 not decided, 1 yes, 2 no, 3 being decided
	from_mod:     int, // the module whose import loaded this one (-1 for the main file)
	from_path:    string,
	from_line:    int,
	from_col:     int,
	rename:       map[u32]u32,
	exports:      map[u32]Ld_Export,
	export_order: [dynamic]u32,
	dyn_attrs:    map[u32]bool, // attributes dynamically assigned onto this module from outside (`mod.x = val`)
	user_aliases: map[u32]int,
	defined:      map[u32]bool,
	native_absent: map[u32]bool, // names bound by `from <native module> import name` where the module has no such attribute (the import raises ImportError)
	native_names: map[u32]bool, // the names that `from <native module> import *` bound so far (the exports of runtime/rt_core_*.inc): what `_exists("name")` sees,
	native_stars: [dynamic]u32, // native modules star-imported at module level (`from posix import *`)
	non_value_exports: map[u32]bool, // exports that cannot be runtime values (e.g. `from math import sin`)
	lazy_err:     map[u32]string, // names bound by a deferred PEP 810 lazy import of an uncompilable Lib module
	unbound_imports: map[u32]bool, // names a failed guarded try/except ImportError import would have bound
	all_names:    [dynamic]u32,
	star_from:    [dynamic]int,
	dyn_star_from: [dynamic]int, // modules with has_dyn_attrs imported via `from mod import *` (in statement order)
	sites:        [dynamic]u32,
	uncond_defs:  map[u32]bool, // unconditional top-level def/class/assign names never deleted at top level
	used_hasattr_fold: bool,    // true when ld_hasattr_mod_guard folded a branch in this module
}

Ld_Import_Info :: struct {
	copies: [dynamic][2]u32, // destination name, source name
	calls:  [dynamic][3]u32, // destination name, the module's __getattr__ function, the attribute name
	mod_gets: [dynamic][3]u32, // destination name, shown module name, attribute name (via getattr(sys.modules[m], attr))
}

Ld_Found_Kind :: enum u8 {
	None,
	File,
	Package,
	Namespace,
	Cffi_Ext, // a CFFI 1.0 API-mode extension module: loaded by the native _cffi_backend, no libpython
	Cffi_Lib, // `<cffi extension>.lib`: the `lib` object of such a module, importable as a submodule (`from pkg._x_cffi.lib import *`)
	Extension,
}

Ld_Found :: struct {
	kind:           Ld_Found_Kind,
	path:           string,
	dir:            string,
	dirs:           [dynamic]string, // for .Namespace: all matching directories in search-path order
	third_party:    bool, // found via --path, PYTHONPATH, or site-packages
	ns_third_party: [dynamic]bool, // parallel to dirs
}

ld_modules:       [dynamic]Loaded_Module
ld_by_name:       map[u32]int
ld_stmt_info:     map[u32]Ld_Import_Info
ld_mod_obj_targets: [dynamic]int
ld_mod_obj_fn:      map[int]u32

ld_guard_cache: map[u32]int // condition node -> ld_names_guard result, decided once before any rewrite changes the nodes
// ld_display_names (mangled name id -> original name) keeps its declaration near the top of this file: // mangled name id -> original (unmangled) interned name
ld_root_dir:      string
ld_sites:         map[u32]^Ld_Site
ld_funcs:         [dynamic]Ld_Func
ld_func_index:    map[u32]int
ld_refs:          map[u32]bool
ld_all_reachable: bool
ld_attr_refs:     map[u32]bool // names read as `x.name` anywhere
ld_mod_refs:      map[u64]bool // (module, name) read as a plain name inside that module (ld_ref_key)
ld_globals_mods:  map[int]bool // modules that call globals(): all of their own functions are reachable (globals() reaches no other module)
ld_has_dyn_attr_mods: bool // true if any loaded module dynamically adds/mutates attributes (has_dyn_attrs)
ld_rt_meth_name:  map[u64]u32  // (mi, lifted_fn_name) -> method attribute name in __canopy_nsN["m"]
ld_rt_meth_cls:   map[u64]u32  // (mi, lifted_fn_name) -> owning runtime class name_id
ld_cls_deferrable: map[u64]bool // (mi, cls_name) -> class has pure creation (no custom meta/unsafe deco/user base __init_subclass__)
ld_cls_def_pos:    map[u64]u32  // (mi, cls_name) -> source pos of deferrable class definition
ld_cls_has_init_subclass: map[u64]bool // (mi, cls_name) -> class defines __init_subclass__
ld_mod_getattr_fn: map[u64]bool // (mi, fn_name) for conditional module __getattr__ closure
ld_attr_prefixes: map[string]bool // constant string prefixes observed in computed getattr/__dict__/dir-startswith
ld_user_computed_refl: bool // non-Lib/third-party user code has unconstrained computed getattr/__dict__
ld_lib_computed_refl:  bool // Lib/third-party code has unconstrained computed getattr/__dict__
ld_user_eval_exec:     bool // non-Lib/third-party user code calls eval/exec (marks all user functions/methods reachable)
ld_mod_computed_refl:  map[int]bool // modules with unconstrained computed getattr/__dict__ (keeps own classes' methods reachable)
ld_pkg_computed_refl:  map[string]bool // top-level third-party packages with cross-module computed getattr (e.g. sympy)
ld_mod_all_attrs:      map[int]bool // modules directly targeted by computed getattr/hasattr (export all attributes)
ld_mod_refl_exprs:     [dynamic]Ld_Attr_Key // (mi, base, 0) where computed getattr/hasattr targeted `base`
ld_mod_refl_chains:    [dynamic]Ld_Attr_Chain // module attr chains targeted by computed getattr/hasattr
ld_mod_refl_names:     [dynamic]Ld_Esc_Name // module names (e.g. sys.modules["m"]) targeted by computed getattr/hasattr
ld_mod_refl_sync_gen:  int
ld_mod_refl_sync_mods: int
ld_mod_refl_sync_n:    int
ld_deferred_globals:     [dynamic]Ld_Def_Global
ld_deferred_global_set:  map[u64]bool // (mi, global_name) currently deferred as pure container binding
ld_pure_dict_globals:    map[u64]bool // (mi, global_name) single-assigned literal dict global (write-only subscripts don't read entries)
ld_deferred_lazy:        [dynamic]Ld_Lazy_Site
ld_dead_lazy_stmts:      map[u32][]u32 // unscanned dead PEP 810 lazy import stmt -> placeholder bound names
ld_const_str_loop:       map[u32][]u32 // active `for v in ["a", "b"]:` loop var -> string literal ids
ld_var_str_prefixes:     map[u32][]string // active `if v.startswith("pfx"):` var -> constant string prefixes
ld_fn_mod_vars:          map[u32]bool // local vars in current function bound directly from sys.modules[...]/import_module(...)
ld_has_subclasses_refl:  bool // reachable __subclasses__ access outside functools._compose_mro
ld_has_unsafe_eval_exec: bool // reachable non-safe eval/exec reference
ld_has_dyn_import:       bool // reachable runtime __import__ / import_module (excluding folded __import__(__name__))

Ld_Lazy_Site :: struct {
	ctx:     Ld_Ctx,
	stmt:    u32,
	names:   [dynamic]u32,
	scanned: bool,
}

Ld_Def_Global :: struct {
	mi:      int,
	name:    u32,
	expr:    u32,
	scanned: bool,
}

Ld_Attr_Key :: struct {
	mi:   int,
	base: u32,
	attr: u32,
}

Ld_Attr_Chain :: struct {
	mi:     int,
	base:   u32,
	segs:   [dynamic]u32, // attribute names in order (len >= 2)
	as_val: bool,         // true if the whole chain is in value position
}

Ld_Esc_Name :: struct {
	mi:   int,
	name: string,
}

ld_name_attr_refs:      map[Ld_Attr_Key]bool    // (mi, base, attr) for `base.attr` in module mi
ld_name_attr_vals:      map[Ld_Attr_Key]bool    // (mi, base, attr) for `base.attr` in value position in module mi
ld_val_names:           map[u64]bool            // (mi, name) for plain Name read in value position
ld_attr_chains:         [dynamic]Ld_Attr_Chain  // attribute chains of len >= 2 (`a.b.c`)
ld_escaped_mod_names:   [dynamic]Ld_Esc_Name    // string-literal module names passed to import_module/__import__/sys.modules[...]
ld_direct_escaped_mods: map[int]bool            // modules explicitly escaped (e.g. sys.modules[__name__])
ld_resolved_mod_attrs:  map[u64]bool            // (target_mi, attr) resolved from multi-hop chains a.b.c
ld_chain_escaped_mods:  map[int]bool            // modules escaped via multi-hop chains or escaped_mod_names
ld_mod_aliases_by_site: map[u64][dynamic]int    // (site_mi, bound_name) -> target module(s)
ld_chains_resolved:     int
ld_esc_names_resolved:  int
ld_in_all_assign: bool // scanning the value of `__all__ = ...`: a globals() there only reads names (types.py builds __all__ from it), it calls nothing
ld_needs_rewrite: bool
ld_cur:           int // the module whose text `source` holds while loading and scanning (-1: none)
ld_func_depth:    int // > 0 while scanning inside a function body
ld_shadows_globals: bool // true while scanning a function that binds `globals` as a parameter or local
rw_bound_top:     map[u32]bool // original top-level names already bound in rw_mi while expanding it

rw_is_builtin_name :: proc(id: u32) -> bool {
	for b in CK_BUILTINS {
		if u32(b.name) == id {
			return true
		}
	}
	text := intern_get(id)
	for b in CK_PY_BUILTINS {
		if b == text {
			return true
		}
	}
	for nb in CK_NEW_BUILTINS {
		if !strings.has_prefix(nb.text, "__canopy_") && nb.text != "<format>" && nb.text == text {
			return true
		}
	}
	for e in CK_EXC_NAMES {
		if e == text {
			return true
		}
	}
	return text == "NotImplemented" || text == "Ellipsis" || text == "__build_class__" || text == "sentinel" ||
		text == "eval" || text == "exec" || text == "compile" || text == "__import__" ||
		text == "__name__" || text == "__doc__" || text == "__package__" || text == "__spec__" ||
		text == "__file__" || text == "__loader__" || text == "__builtins__" || text == "__debug__"
}
ld_pre:           [dynamic]u32
ld_native_pre:    [dynamic]u32
ld_native_done:   map[string]bool
ld_lib_dir:       string
ld_lib_probed:    bool
ld_cli_paths:     []string
ld_env_dirs:      [dynamic]string
ld_env_probed:    bool
ld_site_paths:    [dynamic]string
ld_site_probed:   bool
ld_ext_cache:     map[string][]string // dir -> sorted .so/.pyd filenames in that dir
ld_pkg_ext_cache: map[string]bool // package dir -> whether its directory tree holds any .so/.pyd extension
ld_dir_cache:     map[string]map[string]bool // dir -> exact-case directory entries (for case-sensitive module lookup on macOS/Windows)
ld_guarded_depth: int // > 0 while speculatively loading a module for a guarded try/except ImportError fallback
ld_guarded_abort: bool // set when a speculatively loaded module hits an unguarded C module or C extension
ld_guarded_allow_c: bool // whether the enclosing guarded import permits unsupported C-module / C-extension fallback (Lib/third-party)
ld_guarded_missing_ext: int // EXT_RT_UNITS index when a speculative load aborted due to a missing host C library, else -1
ld_guarded_failed: map[u32]int // name_id -> cached missing_ext (-2: non-ext failure, >= 0: EXT_RT_UNITS idx) for outermost allow_c guarded aborts

ld_math_names := [48]string{
	"sqrt", "floor", "ceil", "trunc", "fabs", "pow", "exp", "log", "log2", "log10",
	"sin", "cos", "tan", "sinh", "cosh", "tanh", "asin", "acos", "atan", "atan2", "hypot", "degrees", "radians",
	"isnan", "isinf", "isfinite", "isclose", "copysign", "fmod", "modf", "frexp", "ldexp", "gcd", "lcm",
	"isqrt", "factorial", "comb", "perm", "prod", "fsum", "dist", "lgamma", "ulp",
	"pi", "e", "tau", "inf", "nan",
}

ld_public_names :: proc() -> []string {
	return ld_math_names[:]
}

// Modules that are C in CPython (built in or extension modules) and that canopy has no native core for.
LD_C_MODULES :: [?]string {
	"_abc", "_ast", "_asyncio", "_bisect", "_blake2", "_bz2", "_codecs", "_collections", "_contextvars", "_csv",
	"_ctypes", "_curses", "_datetime", "_decimal", "_elementtree", "_functools", "_hashlib", "_heapq", "_imp", "_io",
	"_json", "_locale", "_lsprof", "_lzma", "_md5", "_multiprocessing", "_opcode", "_operator", "_pickle",
	"_posixsubprocess", "_queue", "_random", "_sha1", "_sha2", "_sha3", "_signal", "_socket", "_sqlite3", "_sre",
	"_ssl", "_stat", "_statistics", "_string", "_struct", "_suggestions", "_symtable", "_sysconfig", "_thread",
	"_tokenize", "_tracemalloc", "_types", "_typing", "_uuid", "_warnings", "_weakref", "array", "atexit",
	"binascii", "builtins", "cmath", "errno", "faulthandler", "fcntl", "gc", "grp", "itertools", "marshal", "mmap",
	"posix", "pwd", "pyexpat", "readline", "resource", "select", "termios", "time", "unicodedata", "zlib",
	"_codecs_cn", "_codecs_hk", "_codecs_iso2022", "_codecs_jp", "_codecs_kr", "_codecs_tw", "_ctypes_test", "_curses_panel",
	"_dbm", "_hmac", "_interpchannels", "_interpqueues", "_interpreters", "_math_integer", "_multibytecodec", "_posixshmem",
	"_remote_debugging", "_scproxy", "_testbuffer", "_testcapi", "_testclinic", "_testclinic_limited", "_testimportmultiple",
	"_testinternalcapi", "_testlimitedcapi", "_testmultiphase", "_testsinglephase", "_xxtestfuzz", "_zoneinfo", "_zstd", "syslog",
	"xxlimited", "xxlimited_35", "xxlimited_3_13", "xxsubtype",
}

// Lib modules canopy refuses by name until CPython's own file compiles (the person's decision for `random`).
LD_BLOCKED :: [?]string{}

// Lib modules canopy cannot compile yet (docs/GAPS.md): a function-level import of one of them, written in a CPython Lib
// module, raises ImportError when it runs, and the rest of the program compiles. A program's own code gets the compile error.
LD_LAZY_UNCOMPILABLE :: [?]string{"inspect", "subprocess", "http.cookiejar", "ftplib", "traceback", "tracemalloc", "linecache", "sysconfig", "runpy", "multiprocessing", "concurrent.futures.process", "concurrent.futures.interpreter", "cffi._shimmed_dist_utils"}

// Pure-Python Lib wrappers around C extensions canopy does not implement: inside a Lib try/except ImportError, run the except branch.
LD_GUARDED_C_WRAPPERS :: [?]string{}

ld_is_c_module :: proc(name: string) -> bool {
	for c in LD_C_MODULES {
		if c == name {
			return true
		}
	}
	return false
}

ld_dir_of :: proc(path: string) -> string {
	for i := len(path) - 1; i >= 0; i -= 1 {
		if path[i] == '/' || path[i] == '\\' {
			return path[:i]
		}
	}
	return ""
}

ld_join :: proc(dir, leaf: string) -> string {
	if dir == "" {
		return leaf
	}
	return strings.concatenate({dir, "/", leaf})
}

ld_trim_trailing_sep :: proc(path: string) -> string {
	res := path
	for len(res) > 1 {
		last := res[len(res) - 1]
		when ODIN_OS == .Windows {
			is_sep := last == '/' || last == '\\'
		} else {
			is_sep := last == '/'
		}
		if !is_sep {
			break
		}
		res = res[:len(res) - 1]
	}
	return res
}

ld_is_abs_path :: proc(path: string) -> bool {
	if len(path) == 0 {
		return false
	}
	when ODIN_OS == .Windows {
		return path[0] == '/' || path[0] == '\\' || (len(path) >= 2 && path[1] == ':')
	} else {
		return path[0] == '/'
	}
}

ld_dir_seen :: proc(seen: ^[dynamic]os.File_Info, dir: string) -> bool {
	info, err := os.stat(dir, context.allocator)
	if err != nil {
		return false
	}
	for prev in seen^ {
		if os.same_file(prev, info) {
			return true
		}
	}
	append(seen, info)
	return false
}

// CPython 3.15's Lib/: $CANOPY_LIB, else the first well known location that holds bisect.py, else active python3.
ld_lib :: proc() -> string {
	if ld_lib_probed {
		return ld_lib_dir
	}
	ld_lib_probed = true
	if env, found := os.lookup_env("CANOPY_LIB", context.allocator); found && env != "" {
		ld_lib_dir = env
		return ld_lib_dir
	}
	candidates := [?]string {
		"/opt/homebrew/opt/python@3.15/Frameworks/Python.framework/Versions/3.15/lib/python3.15",
		"/usr/local/opt/python@3.15/Frameworks/Python.framework/Versions/3.15/lib/python3.15",
		"/Library/Frameworks/Python.framework/Versions/3.15/lib/python3.15",
		"/usr/local/lib/python3.15",
		"/usr/lib/python3.15",
	}
	for cand in candidates {
		if os.is_file(strings.concatenate({cand, "/bisect.py"})) {
			ld_lib_dir = cand
			return ld_lib_dir
		}
	}
	state, out, _, err := os.process_exec(
		os.Process_Desc{command = {"python3", "-I", "-c", "import os, bisect; print(os.path.dirname(bisect.__file__))"}},
		context.allocator,
	)
	if err == nil && state.exit_code == 0 {
		cand := strings.trim_space(string(out))
		if cand != "" && os.is_file(ld_join(cand, "bisect.py")) {
			ld_lib_dir = cand
		}
	}
	return ld_lib_dir
}

// Existing directories from PYTHONPATH (OS path-list separated: ':' on POSIX, ';' on Windows).
ld_env_paths :: proc() -> []string {
	if ld_env_probed {
		return ld_env_dirs[:]
	}
	ld_env_probed = true
	env, found := os.lookup_env("PYTHONPATH", context.allocator)
	if !found || env == "" {
		return ld_env_dirs[:]
	}
	when ODIN_OS == .Windows {
		sep := ";"
	} else {
		sep := ":"
	}
	seen := make([dynamic]os.File_Info)
	for part in strings.split(env, sep) {
		if part == "" {
			continue
		}
		dir := ld_trim_trailing_sep(part)
		if !os.is_dir(dir) || ld_dir_seen(&seen, dir) {
			continue
		}
		append(&ld_env_dirs, dir)
	}
	return ld_env_dirs[:]
}

// Parse simple .pth files inside a site-packages folder (sorted by filename, matching CPython site.addsitedir):
// non-blank, non-'#', non-'import ...' lines are resolved relative to site_dir and added if they are existing directories.
ld_expand_pth :: proc(site_dir: string, seen: ^[dynamic]os.File_Info) {
	infos, err := os.read_directory_by_path(site_dir, -1, context.allocator)
	if err != nil {
		return
	}
	pth_names := make([dynamic]string)
	for fi in infos {
		if strings.has_suffix(fi.name, ".pth") {
			full := ld_join(site_dir, fi.name)
			if os.is_file(full) {
				append(&pth_names, fi.name)
			}
		}
	}
	slice.sort(pth_names[:])
	for name in pth_names {
		full := ld_join(site_dir, name)
		data, read_err := os.read_entire_file(full, context.allocator)
		if read_err != nil {
			continue
		}
		for raw in strings.split(string(data), "\n") {
			line := strings.trim_space(raw)
			if line == "" || strings.has_prefix(line, "#") {
				continue
			}
			if strings.has_prefix(line, "import ") || strings.has_prefix(line, "import\t") {
				continue
			}
			target := line if ld_is_abs_path(line) else ld_join(site_dir, line)
			target = ld_trim_trailing_sep(target)
			if os.is_dir(target) && !ld_dir_seen(seen, target) {
				append(&ld_site_paths, target)
			}
		}
	}
}

ld_add_site_dir :: proc(raw_dir: string, seen: ^[dynamic]os.File_Info) {
	dir := ld_trim_trailing_sep(strings.trim_space(raw_dir))
	if dir == "" || !os.is_dir(dir) || ld_dir_seen(seen, dir) {
		return
	}
	append(&ld_site_paths, dir)
	ld_expand_pth(dir, seen)
}

// Does `<venv>/pyvenv.cfg` allow system site-packages? If no pyvenv.cfg exists, return true (do not block fallback).
ld_venv_includes_system :: proc(venv: string) -> bool {
	cfg_path := ld_join(venv, "pyvenv.cfg")
	data, err := os.read_entire_file(cfg_path, context.allocator)
	if err != nil {
		return true
	}
	for raw in strings.split(string(data), "\n") {
		line := strings.trim_space(raw)
		eq := strings.index_byte(line, '=')
		if eq < 0 {
			continue
		}
		key := strings.trim_space(line[:eq])
		val := strings.to_lower(strings.trim_space(line[eq + 1:]), context.allocator)
		if key == "include-system-site-packages" {
			return val == "true"
		}
	}
	return false
}

ld_add_venv_lib_dirs :: proc(lib_root: string, seen: ^[dynamic]os.File_Info) {
	if !os.is_dir(lib_root) {
		return
	}
	ld_add_site_dir(ld_join(ld_join(lib_root, "python3.15"), "site-packages"), seen)
	infos, err := os.read_directory_by_path(lib_root, -1, context.allocator)
	if err != nil {
		return
	}
	py_dirs := make([dynamic]string)
	for fi in infos {
		if strings.has_prefix(fi.name, "python") && fi.name != "python3.15" {
			sub := ld_join(lib_root, fi.name)
			if os.is_dir(sub) {
				append(&py_dirs, fi.name)
			}
		}
	}
	slice.sort_by(py_dirs[:], proc(a, b: string) -> bool {
		return a > b
	})
	for name in py_dirs {
		ld_add_site_dir(ld_join(ld_join(lib_root, name), "site-packages"), seen)
	}
}

ld_query_python_site_dirs :: proc(py: string, seen: ^[dynamic]os.File_Info) -> bool {
	script :: "import site\nfor p in site.getsitepackages(): print(p)\nif getattr(site, 'ENABLE_USER_SITE', False):\n u = site.getusersitepackages()\n if u: print(u)"
	state, out, _, err := os.process_exec(os.Process_Desc{command = {py, "-E", "-c", script}}, context.allocator)
	if err != nil || state.exit_code != 0 {
		return false
	}
	for raw in strings.split(string(out), "\n") {
		line := strings.trim_space(raw)
		if line != "" {
			ld_add_site_dir(line, seen)
		}
	}
	return true
}

// Lazily discover site-packages directories (plus their .pth directory lines) from VIRTUAL_ENV and the active python3.
ld_site_dirs :: proc() -> []string {
	if ld_site_probed {
		return ld_site_paths[:]
	}
	ld_site_probed = true
	seen := make([dynamic]os.File_Info)
	venv, has_venv := os.lookup_env("VIRTUAL_ENV", context.allocator)
	venv_isolated := false
	if has_venv && venv != "" {
		venv = ld_trim_trailing_sep(venv)
		when ODIN_OS == .Windows {
			ld_add_site_dir(ld_join(venv, "Lib/site-packages"), &seen)
		} else {
			ld_add_venv_lib_dirs(ld_join(venv, "lib"), &seen)
			ld_add_venv_lib_dirs(ld_join(venv, "lib64"), &seen)
		}
		if !ld_venv_includes_system(venv) {
			venv_isolated = true
		}
	}
	if !venv_isolated {
		py := "python3"
		if has_venv && venv != "" {
			when ODIN_OS == .Windows {
				cand := ld_join(venv, "Scripts/python.exe")
			} else {
				cand := ld_join(venv, "bin/python3")
			}
			if os.is_file(cand) {
				py = cand
			}
		}
		if !ld_query_python_site_dirs(py, &seen) {
			if lib := ld_lib(); lib != "" {
				ld_add_site_dir(ld_join(lib, "site-packages"), &seen)
				ld_add_site_dir(ld_join(lib, "dist-packages"), &seen)
			}
		}
	}
	if pybridge_enabled {
		for sp in pybridge_cfg.sys_paths {
			// Include target Python site-packages, dist-packages, and lib-dynload (skip base stdlib dir so Canopy's CPython 3.15 Lib/ stays primary).
			if strings.contains(sp, "site-packages") || strings.contains(sp, "dist-packages") || strings.has_suffix(sp, "lib-dynload") {
				ld_add_site_dir(sp, &seen)
			}
		}
	}
	return ld_site_paths[:]
}

// Walk a package directory (BFS, bounded) to detect whether any compiled C extension (.so/.pyd) lives inside it.
ld_pkg_has_ext :: proc(dir: string) -> bool {
	if dir == "" {
		return false
	}
	if cached, ok := ld_pkg_ext_cache[dir]; ok {
		return cached
	}
	queue := make([dynamic]string, 0, 16, context.temp_allocator)
	append(&queue, dir)
	found := false
	visited := 0
	for qi := 0; qi < len(queue) && visited < 192 && !found; qi += 1 {
		cur := queue[qi]
		visited += 1
		infos, err := os.read_directory_by_path(cur, -1, context.temp_allocator)
		if err != nil {
			continue
		}
		for fi in infos {
			name := fi.name
			if name == "__pycache__" || name == ".git" || name == "tests" || name == "testing" || name == "doc" || name == "docs" {
				continue
			}
			full := ld_join(cur, name)
			if strings.has_suffix(name, ".so") || strings.has_suffix(name, ".pyd") {
				if os.is_file(full) {
					found = true
					break
				}
			} else if os.is_dir(full) {
				append(&queue, full)
			}
		}
	}
	ld_pkg_ext_cache[dir] = found
	return found
}

// Decide whether importing top-level package/module `first` (part of `full`) should be routed through --pybridge.
ld_is_bridged_top :: proc(ctx: Ld_Ctx, first: string) -> bool {
	if !pybridge_enabled || first == "" {
		return false
	}
	if ld_native_text(first) {
		return false
	}
	f := ld_find_top(first)
	if f.kind == .Extension {
		if ctx.guarded && ld_allows_c_fallback(ctx.mi) {
			return false
		}
		return true
	}
	if f.kind == .Package && f.third_party && ld_pkg_has_ext(f.dir) {
		return true
	}
	if f.kind == .None && ld_is_c_module(first) {
		if ctx.guarded && ld_allows_c_fallback(ctx.mi) {
			return false
		}
		return true
	}
	return false
}

// Collect every identifier referenced by a module AST (used to narrow `from bridged_pkg import *` bindings).
ld_collect_used_names :: proc(root: u32, used: ^map[u32]bool) -> bool {
	all_needed := false
	g_id := intern("globals")
	l_id := intern("locals")
	e_id := intern("eval")
	x_id := intern("exec")
	start := root
	_ = start
	// Scan nodes belonging to the module range [node_start, node_end).
	for i in 0 ..< len(ld_modules) {
		if ld_modules[i].root == root {
			for idx := ld_modules[i].node_start; idx < ld_modules[i].node_end; idx += 1 {
				nd := nodes[idx]
				if nd.kind == .Name {
					used[nd.a] = true
					if nd.a == g_id || nd.a == l_id || nd.a == e_id || nd.a == x_id {
						all_needed = true
					}
				}
			}
			break
		}
	}
	return all_needed
}

// Check whether `entry` exists in `dir` with exact case (matching CPython importlib on case-insensitive filesystems).
ld_dir_has_entry :: proc(dir, entry: string) -> bool {
	scan_dir := "." if dir == "" else dir
	set, cached := ld_dir_cache[scan_dir]
	if !cached {
		set = make(map[string]bool)
		infos, err := os.read_directory_by_path(scan_dir, -1, context.allocator)
		if err == nil {
			for fi in infos {
				set[fi.name] = true
			}
		}
		ld_dir_cache[scan_dir] = set
	}
	return set[entry]
}

// Check for a compiled C extension module (`leaf.so`, `leaf.*.so`, `leaf.pyd`, `leaf.*.pyd`) inside `dir`.
ld_find_ext_in :: proc(dir, leaf: string) -> (string, bool) {
	for suf in ([2]string{".so", ".pyd"}) {
		name := strings.concatenate({leaf, suf})
		if ld_dir_has_entry(dir, name) {
			cand := ld_join(dir, name)
			if os.is_file(cand) {
				return cand, true
			}
		}
	}
	scan_dir := "." if dir == "" else dir
	entries, cached := ld_ext_cache[scan_dir]
	if !cached {
		infos, err := os.read_directory_by_path(scan_dir, -1, context.allocator)
		if err == nil {
			names := make([dynamic]string)
			for fi in infos {
				if strings.has_suffix(fi.name, ".so") || strings.has_suffix(fi.name, ".pyd") {
					if os.is_file(ld_join(dir, fi.name)) {
						append(&names, fi.name)
					}
				}
			}
			slice.sort(names[:])
			entries = names[:]
		}
		ld_ext_cache[scan_dir] = entries
	}
	prefix := strings.concatenate({leaf, "."})
	for name in entries {
		if strings.has_prefix(name, prefix) {
			return ld_join(dir, name), true
		}
	}
	return "", false
}

ld_cffi_ext_cache: map[string]bool

// Is the loaded module `mi` a compiled extension module (its file is a .so or .pyd)?
ld_mod_is_ext :: proc(mi: int) -> bool {
	p := ld_modules[mi].path
	return strings.has_suffix(p, ".so") || strings.has_suffix(p, ".pyd")
}

// The synthetic source of `<cffi extension>.lib`: its globals are the names of the `lib` object, filled at run time, so a star
// import of it (and a module that does one) is a dynamic-attribute module (docs/DESIGN.md, "Dynamic module attributes").
ld_cffi_lib_source :: proc(mod_name: string) -> string {
	parent := mod_name
	if dot := strings.last_index_byte(mod_name, '.'); dot >= 0 {
		parent = mod_name[:dot]
	}
	return fmt.aprintf("from %s import lib as _cffi_lib\nfor _cffi_n in dir(_cffi_lib):\n    globals()[_cffi_n] = getattr(_cffi_lib, _cffi_n)\n", parent)
}

// Is the C extension at `path` a CFFI 1.0 API-mode module (the boilerplate of cffi's `_cffi_include.h`)? Such a module imports
// only a few Py* functions and binds to `_cffi_backend` when it loads, so the native _cffi_backend runs it without libpython.
ld_is_cffi_ext :: proc(path: string) -> bool {
	if cached, known := ld_cffi_ext_cache[path]; known {
		return cached
	}
	res := false
	slash := strings.last_index_byte(path, '/')
	if !strings.has_prefix(path[slash + 1:], "_cffi_backend") {
		if data, err := os.read_entire_file(path, context.allocator); err == nil {
			text := string(data)
			res = strings.contains(text, "_init_cffi_1_0_external_module") && strings.contains(text, "_cffi_backend")
		}
	}
	ld_cffi_ext_cache[path] = res
	return res
}

// The synthetic source of a CFFI 1.0 API-mode extension module: the native _cffi_backend dlopens the file and runs its
// PyInit function, which registers the module; `ffi` and `lib` are what `from pkg._x_cffi import ffi, lib` binds.
ld_cffi_ext_source :: proc(mod_name, path: string) -> string {
	leaf := mod_name
	if dot := strings.last_index_byte(mod_name, '.'); dot >= 0 {
		leaf = mod_name[dot + 1:]
	}
	return fmt.aprintf("import _cffi_backend as _cffi_cb\n_cffi_m = _cffi_cb._load_ext(%q, %q, %q)\n__file__ = _cffi_m.__file__\nffi = _cffi_m.ffi\nlib = _cffi_m.lib\n", mod_name, path, strings.concatenate({"PyInit_", leaf}))
}

// The module `leaf` inside folder `dir`: a package (leaf/__init__.py), a pure-Python file (leaf.py), a compiled
// C extension (leaf.so / leaf.*.so / leaf.pyd / leaf.*.pyd), or a namespace package (a folder without __init__.py).
ld_find_in :: proc(dir, leaf: string) -> Ld_Found {
	sub := ld_join(dir, leaf)
	if ld_dir_has_entry(dir, leaf) {
		init := strings.concatenate({sub, "/__init__.py"})
		if ld_dir_has_entry(sub, "__init__.py") && os.is_file(init) {
			return Ld_Found{kind = .Package, path = init, dir = sub}
		}
	}
	py_name := strings.concatenate({leaf, ".py"})
	if ld_dir_has_entry(dir, py_name) {
		file := ld_join(dir, py_name)
		if os.is_file(file) {
			return Ld_Found{kind = .File, path = file, dir = dir}
		}
	}
	if ext_path, is_ext := ld_find_ext_in(dir, leaf); is_ext {
		if !pybridge_enabled && ld_is_cffi_ext(ext_path) {
			return Ld_Found{kind = .Cffi_Ext, path = ext_path, dir = dir}
		}
		return Ld_Found{kind = .Extension, path = ext_path, dir = dir}
	}
	if ld_dir_has_entry(dir, leaf) && os.is_dir(sub) {
		return Ld_Found{kind = .Namespace, path = sub, dir = sub}
	}
	return Ld_Found{}
}

// Search `dirs` in order for `leaf`. Returns immediately on the first regular package, file, or C extension; collects namespace portions otherwise.
ld_find_in_dirs :: proc(dirs: []string, leaf: string, third_party: bool, ns_dirs: ^[dynamic]string, ns_tp: ^[dynamic]bool, ns_seen: ^[dynamic]os.File_Info) -> Ld_Found {
	for d in dirs {
		f := ld_find_in(d, leaf)
		if f.kind == .File || f.kind == .Package || f.kind == .Extension || f.kind == .Cffi_Ext {
			f.third_party = third_party
			return f
		}
		if f.kind == .Namespace && !ld_dir_seen(ns_seen, f.dir) {
			append(ns_dirs, f.dir)
			append(ns_tp, third_party)
		}
	}
	return Ld_Found{}
}

// High-priority regular module/package lookup (script dir, --path, PYTHONPATH) before Lib/ and native modules.
ld_find_before_lib :: proc(name: string) -> Ld_Found {
	ns_dirs := make([dynamic]string)
	ns_tp := make([dynamic]bool)
	ns_seen := make([dynamic]os.File_Info)
	if f := ld_find_in_dirs({ld_root_dir}, name, false, &ns_dirs, &ns_tp, &ns_seen); f.kind != .None {
		return f
	}
	if f := ld_find_in_dirs(ld_cli_paths, name, true, &ns_dirs, &ns_tp, &ns_seen); f.kind != .None {
		return f
	}
	if f := ld_find_in_dirs(ld_env_paths(), name, true, &ns_dirs, &ns_tp, &ns_seen); f.kind != .None {
		return f
	}
	return Ld_Found{}
}

// A top-level module in CPython's sys.path order:
//   script dir -> --path dirs -> PYTHONPATH -> CPython stdlib Lib/ -> site-packages (+ .pth dirs).
// A regular package or file at any tier beats a PEP 420 namespace package; namespace portions accumulate across all tiers.
ld_find_top :: proc(name: string) -> Ld_Found {
	ns_dirs := make([dynamic]string)
	ns_tp := make([dynamic]bool)
	ns_seen := make([dynamic]os.File_Info)
	if f := ld_find_in_dirs({ld_root_dir}, name, false, &ns_dirs, &ns_tp, &ns_seen); f.kind != .None {
		return f
	}
	if f := ld_find_in_dirs(ld_cli_paths, name, true, &ns_dirs, &ns_tp, &ns_seen); f.kind != .None {
		return f
	}
	if f := ld_find_in_dirs(ld_env_paths(), name, true, &ns_dirs, &ns_tp, &ns_seen); f.kind != .None {
		return f
	}
	if lib := ld_lib(); lib != "" {
		if f := ld_find_in_dirs({lib}, name, false, &ns_dirs, &ns_tp, &ns_seen); f.kind != .None {
			return f
		}
	}
	if f := ld_find_in_dirs(ld_site_dirs(), name, true, &ns_dirs, &ns_tp, &ns_seen); f.kind != .None {
		return f
	}
	if len(ns_dirs) > 0 {
		return Ld_Found{kind = .Namespace, path = ns_dirs[0], dir = ns_dirs[0], dirs = ns_dirs, third_party = ns_tp[0], ns_third_party = ns_tp}
	}
	return Ld_Found{}
}

// A submodule `leaf` inside package `parent_mi` (supports both regular packages and multi-portion PEP 420 namespace packages).
ld_find_sub :: proc(parent_mi: int, leaf: string) -> Ld_Found {
	parent := &ld_modules[parent_mi]
	if leaf == "lib" && ld_mod_is_ext(parent_mi) {
		return Ld_Found{kind = .Cffi_Lib, path = strings.concatenate({parent.path, "#lib"}), dir = parent.dir, third_party = parent.is_third_party}
	}
	if !parent.is_namespace {
		f := ld_find_in(parent.dir, leaf)
		f.third_party = parent.is_third_party
		return f
	}
	ns_dirs := make([dynamic]string)
	ns_tp := make([dynamic]bool)
	ns_seen := make([dynamic]os.File_Info)
	for d, i in parent.ns_dirs {
		tp := parent.ns_third_party[i] if i < len(parent.ns_third_party) else parent.is_third_party
		f := ld_find_in(d, leaf)
		if f.kind == .File || f.kind == .Package || f.kind == .Extension || f.kind == .Cffi_Ext {
			f.third_party = tp
			return f
		}
		if f.kind == .Namespace && !ld_dir_seen(&ns_seen, f.dir) {
			append(&ns_dirs, f.dir)
			append(&ns_tp, tp)
		}
	}
	if len(ns_dirs) > 0 {
		return Ld_Found{kind = .Namespace, path = ns_dirs[0], dir = ns_dirs[0], dirs = ns_dirs, third_party = ns_tp[0], ns_third_party = ns_tp}
	}
	return Ld_Found{}
}

ld_lib_real_dir:    string
ld_lib_real_probed: bool

ld_lib_prefix:      string
ld_lib_real_prefix: string
ld_in_lib_cache:    map[string]bool

// Is `path` a file of CPython's Lib/? The loader finds a Lib module under the folder ld_lib() names (for example the
// `opt/` symlink of a Homebrew install) but also under the real folder (`Cellar/...`) when the main file is itself in
// Lib/, so both spellings count: a prefix test on the string alone treated the same file as a program file.
// Third-party packages inside `<Lib>/site-packages/` or `<Lib>/dist-packages/` are excluded.
ld_in_lib :: proc(path: string) -> bool {
	if cached, found := ld_in_lib_cache[path]; found {
		return cached
	}
	lib := ld_lib()
	if lib == "" {
		return false
	}
	if !ld_lib_real_probed {
		ld_lib_real_probed = true
		for len(lib) > 1 && lib[len(lib) - 1] == '/' {
			lib = lib[:len(lib) - 1]
		}
		ld_lib_prefix = strings.concatenate({lib, "/"})
		ld_lib_real_dir = lib
		if absolute, err := os.get_absolute_path(lib, context.allocator); err == nil {
			ld_lib_real_dir = absolute
		}
		ld_lib_real_prefix = strings.concatenate({ld_lib_real_dir, "/"})
	}
	result := false
	if strings.has_prefix(path, ld_lib_prefix) {
		rel := path[len(ld_lib_prefix):]
		result = !strings.has_prefix(rel, "site-packages/") && !strings.has_prefix(rel, "dist-packages/")
	} else {
		real := path
		if absolute, err := os.get_absolute_path(path, context.temp_allocator); err == nil {
			real = absolute
		}
		if strings.has_prefix(real, ld_lib_real_prefix) {
			rel := real[len(ld_lib_real_prefix):]
			result = !strings.has_prefix(rel, "site-packages/") && !strings.has_prefix(rel, "dist-packages/")
		}
	}
	ld_in_lib_cache[strings.clone(path)] = result
	return result
}

// May module `mi` take the `except ImportError:` fallback for unsupported C modules and C extensions?
// Enabled for CPython Lib/ modules and third-party packages (--path, PYTHONPATH, site-packages), not user-root files.
ld_allows_c_fallback :: proc(mi: int) -> bool {
	return ld_in_lib(ld_modules[mi].path) || ld_modules[mi].is_third_party
}

ld_unit_lib_tp: [dynamic]i8 // per source_unit cache: 0 = unknown, 1 = false, 2 = true

// True when `pos` belongs to a CPython Lib/ module or a third-party package (--path, PYTHONPATH, site-packages).
// User-root scripts and script-directory sibling modules return false, keeping strict user-code diagnostics intact.
ld_pos_is_lib_or_tp :: proc(pos: u32) -> bool {
	if !source_is_combined {
		return false
	}
	unit := unit_of_pos(pos)
	if unit < len(ld_unit_lib_tp) && ld_unit_lib_tp[unit] != 0 {
		return ld_unit_lib_tp[unit] == 2
	}
	if len(ld_unit_lib_tp) < len(source_units) {
		resize(&ld_unit_lib_tp, len(source_units))
	}
	res := (unit < len(ld_modules) && ld_modules[unit].is_third_party) || (unit < len(source_units) && ld_in_lib(source_units[unit].path))
	if unit < len(ld_unit_lib_tp) {
		ld_unit_lib_tp[unit] = 2 if res else 1
	}
	return res
}

ld_pos_mod_name :: proc(pos: u32) -> string {
	if !source_is_combined {
		return ""
	}
	unit := unit_of_pos(pos)
	if unit <= 0 || unit >= len(ld_modules) {
		return ""
	}
	if ld_modules[unit].shown_name != "" {
		return ld_modules[unit].shown_name
	}
	return ld_modules[unit].name_text
}

ld_mangle :: proc(mi: int, name: u32) -> u32 {
	if mi == 0 {
		return name
	}
	if ld_modules[mi].prefix == "" {
		ld_modules[mi].prefix = ld_prefix_text(mi)
	}
	m := intern(fmt.tprintf("%s%s", ld_modules[mi].prefix, intern_get(name)))
	ld_display_names[m] = name
	return m
}

ld_add_export :: proc(mi: int, name: u32, kind: Ld_Export_Kind, mangled: u32, set_rename: bool, order: int) {
	rec := &ld_modules[mi]
	kind := kind
	if old, exists := rec.exports[name]; !exists {
		append(&rec.export_order, name)
	} else if (old.kind == .Global && kind == .Func) || (old.kind == .Func && kind == .Func && old.order != order) {
		kind = .Global
	}
	rec.exports[name] = Ld_Export{kind = kind, mangled = mangled, order = order}
	if set_rename {
		rec.rename[name] = mangled
	}
}

ld_new_module :: proc(name_id: u32, f: Ld_Found, parent: int) -> Loaded_Module {
	text := intern_get(name_id)
	is_pkg := f.kind == .Package || f.kind == .Namespace
	is_ns := f.kind == .Namespace
	pkg := ""
	if is_pkg {
		pkg = text
	} else if dot := strings.last_index_byte(text, '.'); dot >= 0 {
		pkg = text[:dot]
	}
	ns_dirs: [dynamic]string
	ns_tp: [dynamic]bool
	if is_ns {
		if len(f.dirs) > 0 {
			ns_dirs = f.dirs
			ns_tp = f.ns_third_party
		} else if f.dir != "" {
			ns_dirs = make([dynamic]string, 0, 1)
			append(&ns_dirs, f.dir)
			ns_tp = make([dynamic]bool, 0, 1)
			append(&ns_tp, f.third_party)
		}
	}
	return Loaded_Module {
		name = name_id,
		name_text = text,
		path = f.path,
		dir = f.dir,
		pkg = pkg,
		node_start = u32(len(nodes)),
		is_package = is_pkg,
		is_namespace = is_ns,
		ns_dirs = ns_dirs,
		is_third_party = f.third_party,
		ns_third_party = ns_tp,
		parent = parent,
		replaced_by = -1,
		from_mod = -1,
		rename = make(map[u32]u32),
		exports = make(map[u32]Ld_Export),
		export_order = make([dynamic]u32, 0, 8),
		user_aliases = make(map[u32]int),
		defined = make(map[u32]bool),
		all_names = make([dynamic]u32, 0, 8),
		star_from = make([dynamic]int, 0, 4),
		dyn_star_from = make([dynamic]int, 0, 2),
		sites = make([dynamic]u32, 0, 8),
	}
}

// ---------------------------------------------------------------------------
// Names a module body binds (static), `__all__`
// ---------------------------------------------------------------------------

ld_static_target :: proc(mi: int, target: u32) {
	nd := nodes[target]
	#partial switch nd.kind {
	case .Name:
		ld_modules[mi].defined[nd.a] = true
	case .Starred:
		ld_static_target(mi, nd.a)
	case .Tuple_Display, .List_Display:
		for item in list_get(nd.a) {
			ld_static_target(mi, item)
		}
	}
}

// `__all__ = [...]` / `(...)` of string literals
ld_note_all :: proc(mi: int, value: u32) {
	vn := nodes[value]
	if vn.kind != .List_Display && vn.kind != .Tuple_Display {
		ld_modules[mi].all_bad = true
		return
	}
	clear(&ld_modules[mi].all_names)
	for item in list_get(vn.a) {
		if nodes[item].kind != .Str_Lit {
			ld_modules[mi].all_bad = true
			return
		}
		append(&ld_modules[mi].all_names, nodes[item].a)
	}
	ld_modules[mi].has_all = true
}

ld_note_all_extend :: proc(mi: int, value: u32) {
	if !ld_modules[mi].has_all || ld_modules[mi].all_bad {
		ld_modules[mi].all_bad = true
		return
	}
	vn := nodes[value]
	if vn.kind != .List_Display && vn.kind != .Tuple_Display {
		ld_modules[mi].all_bad = true
		return
	}
	for item in list_get(vn.a) {
		if nodes[item].kind != .Str_Lit {
			ld_modules[mi].all_bad = true
			return
		}
		append(&ld_modules[mi].all_names, nodes[item].a)
	}
}

ld_static_names :: proc(mi: int, ref: u32) {
	all_id := intern("__all__")
	for stmt in list_get(ref) {
		nd := nodes[stmt]
		#partial switch nd.kind {
		case .Func_Def, .Class_Def:
			ld_modules[mi].defined[nd.a] = true
		case .Assign:
			ld_static_target(mi, nd.a)
			for t in list_get(nd.c) {
				ld_static_target(mi, t)
			}
			if nodes[nd.a].kind == .Name && nodes[nd.a].a == all_id {
				ld_note_all(mi, nd.b)
			}
		case .Ann_Assign:
			ld_static_target(mi, nd.a)
			if nodes[nd.a].kind == .Name && nodes[nd.a].a == all_id && nd.c != 0 {
				ld_note_all(mi, nd.c)
			}
		case .Aug_Assign:
			ld_static_target(mi, nd.a)
			if nodes[nd.a].kind == .Name && nodes[nd.a].a == all_id {
				if nd.op == .Add {
					ld_note_all_extend(mi, nd.b)
				} else {
					ld_modules[mi].all_bad = true
				}
			}
		case .Expr_Stmt:
			if nodes[nd.a].kind == .Call && nodes[nodes[nd.a].a].kind == .Attribute {
				recv := nodes[nodes[nd.a].a].a
				meth := intern_get(nodes[nodes[nd.a].a].b)
				if nodes[recv].kind == .Name && nodes[recv].a == all_id && (meth == "extend" || meth == "append") {
					cargs := list_get(nodes[nd.a].b)
					if meth == "extend" && len(cargs) == 1 && nodes[nd.a].c == 0 && (nodes[cargs[0]].kind == .List_Display || nodes[cargs[0]].kind == .Tuple_Display) {
						ld_note_all_extend(mi, cargs[0])
					} else if meth == "append" && len(cargs) == 1 && nodes[nd.a].c == 0 && nodes[cargs[0]].kind == .Str_Lit && ld_modules[mi].has_all && !ld_modules[mi].all_bad {
						append(&ld_modules[mi].all_names, nodes[cargs[0]].a)
					} else if ld_in_lib(ld_modules[mi].path) {
						ld_modules[mi].all_bad = true
					}
				}
			}
		case .For:
			ld_static_target(mi, nd.a)
			ld_static_names(mi, nd.c)
		case .If:
			switch ld_main_guard(mi, nd.a) {
			case 1:
				ld_static_names(mi, nd.c)
			case 2:
				ld_static_names(mi, nd.b)
			case:
				ld_static_names(mi, nd.b)
				ld_static_names(mi, nd.c)
			}
		case .While:
			ld_static_names(mi, nd.b)
		case .Try:
			for blk in ck_try_blocks(nd) {
				ld_static_names(mi, blk)
			}
		case .Import:
			words := list_get(nd.a)
			for i := 0; i + 1 < len(words); i += 2 {
				bound := words[i + 1]
				if bound == 0 {
					text := intern_get(words[i])
					if dot := strings.index_byte(text, '.'); dot >= 0 {
						text = text[:dot]
					}
					bound = intern(text)
				}
				ld_modules[mi].defined[bound] = true
			}
		case .Import_From:
			if nd.d != 1 {
				names := list_get(nd.c)
				for i := 0; i + 1 < len(names); i += 2 {
					bound := names[i + 1] if names[i + 1] != 0 else names[i]
					ld_modules[mi].defined[bound] = true
					ld_note_native_from(mi, nd.a, names[i], bound)
				}
			}
			if nd.d == 1 && nd.b == 0 {
				star_text := intern_get(nd.a)
				if star_text != "math" && ld_native_text(star_text) && native_module_known(star_text) {
					if ext, _, is_ext := ext_unit_for_native_mod(star_text); is_ext && !ext_probe_available(ext) {
						continue
					}
					for nm in NATIVE_MODULES[native_find(star_text)].exports {
						ld_modules[mi].native_names[intern(nm)] = true
					}
					found_ns := false
					for existing in ld_modules[mi].native_stars {
						if existing == nd.a {
							found_ns = true
							break
						}
					}
					if !found_ns {
						append(&ld_modules[mi].native_stars, nd.a)
					}
				}
			}
		}
	}
}

// Does the module (or a module it star-imports) bind `name`?
ld_defines :: proc(mi: int, name: u32, depth: int) -> bool {
	if ld_modules[mi].defined[name] {
		return true
	}
	if depth < 6 {
		if rep := ld_modules[mi].replaced_by; rep >= 0 && rep != mi {
			if ld_defines(rep, name, depth + 1) {
				return true
			}
		}
		for s in ld_modules[mi].star_from {
			if ld_defines(s, name, depth + 1) {
				return true
			}
		}
	}
	return false
}

// Evaluate `sys.version_info[0] <op> N` or `sys.version_info <op> (M, ...)` against CPython 3.15.3.
// Returns 1 (always false), 2 (always true), or 0 (not recognized).
ld_version_guard :: proc(cond: u32) -> int {
	nd := nodes[cond]
	// `hasattr(socket, 'AF_UNIX')` (e.g. Lib/asyncio/streams.py:11)
	if nd.kind == .Call && nd.c == 0 && nodes[nd.a].kind == .Name && intern_get(nodes[nd.a].a) == "hasattr" {
		hargs := list_get(nd.b)
		if len(hargs) == 2 && nodes[hargs[0]].kind == .Name && intern_get(nodes[hargs[0]].a) == "socket" && nodes[hargs[1]].kind == .Str_Lit && intern_get(nodes[hargs[1]].a) == "AF_UNIX" {
			when ODIN_OS == .Windows {
				return 1
			} else {
				return 2
			}
		}
	}
	if nd.kind != .Compare {
		return 0
	}
	words := list_get(nd.b)
	if len(words) != 2 {
		return 0
	}
	op := Op(words[0])
	rhs := nodes[words[1]]
	lhs := nodes[nd.a]
	// `sys.platform == <str>` / `sys.platform != <str>` / `_sys.platform in [<str>, ...]`
	if lhs.kind == .Attribute && nodes[lhs.a].kind == .Name &&
	   (intern_get(nodes[lhs.a].a) == "sys" || intern_get(nodes[lhs.a].a) == "_sys") && intern_get(lhs.b) == "platform" {
		plat := "linux"
		when ODIN_OS == .Darwin {
			plat = "darwin"
		} else when ODIN_OS == .Windows {
			plat = "win32"
		}
		if rhs.kind == .Str_Lit && (op == .Eq || op == .Ne) {
			eq := intern_get(rhs.a) == plat
			res := eq if op == .Eq else !eq
			return 2 if res else 1
		}
		if (rhs.kind == .List_Display || rhs.kind == .Tuple_Display || rhs.kind == .Set_Display) && (op == .In || op == .Not_In) {
			found := false
			all_str := true
			for item in list_get(rhs.a) {
				if nodes[item].kind != .Str_Lit {
					all_str = false
					break
				}
				if intern_get(nodes[item].a) == plat {
					found = true
				}
			}
			if all_str {
				res := found if op == .In else !found
				return 2 if res else 1
			}
		}
	}
	// `os.name == <str>` / `_os.name == <str>` / `!= <str>`
	if lhs.kind == .Attribute && nodes[lhs.a].kind == .Name &&
	   (intern_get(nodes[lhs.a].a) == "os" || intern_get(nodes[lhs.a].a) == "_os") && intern_get(lhs.b) == "name" &&
	   rhs.kind == .Str_Lit && (op == .Eq || op == .Ne) {
		os_name := "posix"
		when ODIN_OS == .Windows {
			os_name = "nt"
		}
		eq := intern_get(rhs.a) == os_name
		res := eq if op == .Eq else !eq
		return 2 if res else 1
	}
	// `sys.version_info[0] <op> <int>`
	if lhs.kind == .Subscript && nodes[lhs.a].kind == .Attribute && nodes[nodes[lhs.a].a].kind == .Name &&
	   intern_get(nodes[nodes[lhs.a].a].a) == "sys" && intern_get(nodes[lhs.a].b) == "version_info" &&
	   nodes[lhs.b].kind == .Int_Lit && .Big_Lit not_in nodes[lhs.b].flags &&
	   rhs.kind == .Int_Lit && .Big_Lit not_in rhs.flags {
		ver := [3]i64{3, 15, 3}
		idx := i64(nodes[lhs.b].a)
		if idx < 0 || idx >= 3 {
			return 0
		}
		lv := ver[idx]
		rv := i64(rhs.a)
		res: bool
		#partial switch op {
		case .Lt: res = lv < rv
		case .Le: res = lv <= rv
		case .Gt: res = lv > rv
		case .Ge: res = lv >= rv
		case .Eq: res = lv == rv
		case .Ne: res = lv != rv
		case: return 0
		}
		return 2 if res else 1
	}
	// `sys.version_info <op> (<int>, ...)`
	if lhs.kind == .Attribute && nodes[lhs.a].kind == .Name &&
	   intern_get(nodes[lhs.a].a) == "sys" && intern_get(lhs.b) == "version_info" &&
	   rhs.kind == .Tuple_Display {
		items := list_get(rhs.a)
		if len(items) == 0 || len(items) > 3 {
			return 0
		}
		ver := [3]i64{3, 15, 3}
		cmp := 0
		for item, k in items {
			in_ := nodes[item]
			if in_.kind != .Int_Lit || .Big_Lit in in_.flags {
				return 0
			}
			rv := i64(in_.a)
			if ver[k] < rv {
				cmp = -1
				break
			} else if ver[k] > rv {
				cmp = 1
				break
			}
		}
		if cmp == 0 && len(items) < 3 {
			cmp = 1 // (3, 15, 3) > (3, 15) and (3, 15, 3) > (3,)
		}
		res: bool
		#partial switch op {
		case .Lt: res = cmp < 0
		case .Le: res = cmp <= 0
		case .Gt: res = cmp > 0
		case .Ge: res = cmp >= 0
		case .Eq: res = cmp == 0
		case .Ne: res = cmp != 0
		case: return 0
		}
		return 2 if res else 1
	}
	return 0
}

// Determine whether module-level name `nm` in `mi` is unconditionally assigned a single constant bool (1 = False, 2 = True, 0 = unknown).
ld_const_bool_name :: proc(mi: int, nm: u32, stmts: []u32, val: ^int, only_none := false) -> bool {
	for s in stmts {
		sn := nodes[s]
		#partial switch sn.kind {
		case .Assign:
			if sn.c == 0 && nodes[sn.a].kind == .Name && nodes[sn.a].a == nm {
				vn := nodes[sn.b]
				v := 0
				if vn.kind == .None_Lit {
					v = 1
				} else if only_none {
					return false
				} else if (vn.kind == .Int_Lit && .Big_Lit not_in vn.flags) || vn.kind == .Bool_Lit {
					v = 2 if vn.a != 0 else 1
				} else if vg := ld_version_guard(sn.b); vg != 0 {
					v = vg
				}
				if v == 0 || (val^ != 0 && val^ != v) {
					return false
				}
				val^ = v
			}
		case .If:
			vg := ld_version_guard(sn.a)
			if vg == 1 {
				if !ld_const_bool_name(mi, nm, list_get(sn.c), val, only_none) {
					return false
				}
			} else if vg == 2 {
				if !ld_const_bool_name(mi, nm, list_get(sn.b), val, only_none) {
					return false
				}
			} else {
				// non-folded if: abort if either branch assigns `nm`
				if ld_assigns_name(list_get(sn.b), nm) || ld_assigns_name(list_get(sn.c), nm) {
					return false
				}
			}
		case .Try:
			tbody := list_get(sn.a)
			unavailable := false
			for ts in tbody {
				tn := nodes[ts]
				mn := ""
				if tn.kind == .Import {
					words := list_get(tn.a)
					if len(words) >= 2 {
						mn = intern_get(words[0])
					}
				} else if tn.kind == .Import_From && tn.b == 0 && tn.a != 0 {
					mn = intern_get(tn.a)
				}
				if mn != "" {
					if dot := strings.index_byte(mn, '.'); dot >= 0 {
						mn = mn[:dot]
					}
					when ODIN_OS != .Windows {
						if mn == "msvcrt" || mn == "winreg" || mn == "_winapi" || mn == "nt" {
							unavailable = true
							break
						}
					}
					if !ld_native_text(mn) {
						ff := ld_find_top(mn)
						if ff.kind == .Extension || (ff.kind == .None && ld_is_c_module(mn)) {
							unavailable = true
							break
						}
					} else if ext, _, is_ext := ext_unit_for_native_mod(mn); is_ext {
						if !ext_probe_available(ext) {
							unavailable = true
							break
						}
					}
				}
			}
			if unavailable && ld_catches_import_error(sn) {
				for h in list_get(sn.b) {
					typ := nodes[h].a
					if typ == 0 || ld_names_import_error(typ) {
						if !ld_const_bool_name(mi, nm, list_get(nodes[h].c), val, only_none) {
							return false
						}
						break
					}
				}
			} else {
				for blk in ck_try_blocks(sn) {
					if ld_assigns_name(list_get(blk), nm) {
						return false
					}
				}
			}
		}
	}
	return true
}

ld_assigns_name :: proc(stmts: []u32, nm: u32) -> bool {
	for s in stmts {
		sn := nodes[s]
		if sn.kind == .Assign && nodes[sn.a].kind == .Name && nodes[sn.a].a == nm {
			return true
		}
	}
	return false
}

// Is `name` imported from `typing` as `TYPE_CHECKING` (and never reassigned in module `mi`)?
ld_is_type_checking_name :: proc(mi: int, name: u32) -> bool {
	imported := false
	for s in list_get(nodes[ld_modules[mi].root].a) {
		sn := nodes[s]
		#partial switch sn.kind {
		case .Import_From:
			if sn.b == 0 && sn.a != 0 && intern_get(sn.a) == "typing" && sn.d == 0 {
				names := list_get(sn.c)
				for i := 0; i + 1 < len(names); i += 2 {
					bound := names[i + 1] if names[i + 1] != 0 else names[i]
					if bound == name && intern_get(names[i]) == "TYPE_CHECKING" {
						imported = true
					}
				}
			}
		case .Assign:
			if nodes[sn.a].kind == .Name && nodes[sn.a].a == name {
				return false
			}
		}
	}
	return imported
}

// Is `name` imported via `import typing [as name]` (and never reassigned in module `mi`)?
ld_is_typing_mod_name :: proc(mi: int, name: u32) -> bool {
	imported := false
	for s in list_get(nodes[ld_modules[mi].root].a) {
		sn := nodes[s]
		#partial switch sn.kind {
		case .Import:
			words := list_get(sn.a)
			for i := 0; i + 1 < len(words); i += 2 {
				bound := words[i + 1] if words[i + 1] != 0 else words[i]
				if bound == name && intern_get(words[i]) == "typing" {
					imported = true
				}
			}
		case .Assign:
			if nodes[sn.a].kind == .Name && nodes[sn.a].a == name {
				return false
			}
		}
	}
	return imported
}

// Fold `if TYPE_CHECKING:` / `if typing.TYPE_CHECKING:` / `if not TYPE_CHECKING:` / `if TYPE_CHECKING and ...:`.
// Returns 1 (always False at runtime), 2 (always True), or 0 (unknown).
ld_type_checking_guard :: proc(mi: int, cond: u32) -> int {
	if cond == 0 {
		return 0
	}
	nd := nodes[cond]
	#partial switch nd.kind {
	case .Name:
		if ld_is_type_checking_name(mi, nd.a) {
			return 1
		}
	case .Attribute:
		if intern_get(nd.b) == "TYPE_CHECKING" && nodes[nd.a].kind == .Name && ld_is_typing_mod_name(mi, nodes[nd.a].a) {
			return 1
		}
	case .Unary:
		if nd.op == .Not {
			inner := ld_type_checking_guard(mi, nd.a)
			if inner == 1 {
				return 2
			}
			if inner == 2 {
				return 1
			}
		}
	case .Bool_Op:
		if nd.op == .And {
			if ld_type_checking_guard(mi, nd.a) == 1 || ld_type_checking_guard(mi, nd.b) == 1 {
				return 1
			}
		}
	}
	return 0
}

// 1: `__name__ == "__main__"` (false in every module but the main file), 2: `__name__ != "__main__"` (true), 0: anything else
ld_main_guard :: proc(mi: int, cond: u32) -> int {
	if cond == 0 {
		return 0
	}
	if tcg := ld_type_checking_guard(mi, cond); tcg != 0 {
		return tcg
	}
	if mi == 0 {
		return 0
	}
	nd := nodes[cond]
	if guard := ld_names_guard(mi, cond); guard != 0 {
		return guard
	}
	if ld_allows_c_fallback(mi) {
		if vg := ld_version_guard(cond); vg != 0 {
			return vg
		}
		if nd.kind == .Name {
			val := 0
			if ld_const_bool_name(mi, nd.a, list_get(nodes[ld_modules[mi].root].a), &val) && val != 0 {
				return val
			}
		}
		if nd.kind == .Unary && nd.op == .Not && nodes[nd.a].kind == .Name {
			val := 0
			if ld_const_bool_name(mi, nodes[nd.a].a, list_get(nodes[ld_modules[mi].root].a), &val) && val != 0 {
				return 1 if val == 2 else 2
			}
		}
		if nd.kind == .Compare && nodes[nd.a].kind == .Name {
			cwords := list_get(nd.b)
			if len(cwords) == 2 && nodes[cwords[1]].kind == .None_Lit && (cwords[0] == u32(Op.Is) || cwords[0] == u32(Op.Is_Not)) {
				val := 0
				if ld_const_bool_name(mi, nodes[nd.a].a, list_get(nodes[ld_modules[mi].root].a), &val, true) && val == 1 {
					return 2 if cwords[0] == u32(Op.Is) else 1
				}
			}
		}
		if hg := ld_hasattr_mod_guard(mi, cond); hg != 0 {
			return hg
		}
		if nd.kind == .Unary && nd.op == .Not {
			if hg := ld_hasattr_mod_guard(mi, nd.a); hg != 0 {
				return 1 if hg == 2 else 2
			}
		}
		if nd.kind == .Bool_Op {
			g1 := ld_main_guard(mi, nd.a)
			g2 := ld_main_guard(mi, nd.b)
			if nd.op == .And {
				if g1 == 1 || g2 == 1 { return 1 }
				if g1 == 2 && g2 == 2 { return 2 }
			} else if nd.op == .Or {
				if g1 == 2 || g2 == 2 { return 2 }
				if g1 == 1 && g2 == 1 { return 1 }
			}
		}
	}
	if nd.kind != .Compare || nodes[nd.a].kind != .Name || nodes[nd.a].a != u32(Name_Id.Dunder_Name) {
		return 0
	}
	words := list_get(nd.b)
	if len(words) != 2 || nodes[words[1]].kind != .Str_Lit || intern_get(nodes[words[1]].a) != "__main__" {
		return 0
	}
	if words[0] == u32(Op.Eq) {
		return 1
	}
	if words[0] == u32(Op.Ne) {
		return 2
	}
	return 0
}

// Fold `hasattr(stdlib_mod, "name")` -> 2 (true) in Lib/site-packages when `stdlib_mod` is an
// already-loaded CPython Lib module whose AST unconditionally defines `name` at top level and
// never deletes it (e.g. `typing_extensions.py` Python-3.8..3.14 compatibility `if hasattr(typing, ...)`).
ld_hasattr_mod_guard :: proc(mi: int, cond: u32) -> int {
	if cond == 0 {
		return 0
	}
	nd := nodes[cond]
	if nd.kind != .Call || nd.c != 0 || nodes[nd.a].kind != .Name || intern_get(nodes[nd.a].a) != "hasattr" {
		return 0
	}
	args := list_get(nd.b)
	if len(args) != 2 || nodes[args[0]].kind != .Name || nodes[args[1]].kind != .Str_Lit {
		return 0
	}
	mod_var := nodes[args[0]].a
	attr_id := nodes[args[1]].a
	tmi := -1
	if u_tmi, ok := ld_modules[mi].user_aliases[mod_var]; ok {
		tmi = u_tmi
	} else {
		for s in list_get(nodes[ld_modules[mi].root].a) {
			sn := nodes[s]
			if sn.kind != .Import {
				continue
			}
			words := list_get(sn.a)
			for i := 0; i + 1 < len(words); i += 2 {
				bound := words[i + 1] if words[i + 1] != 0 else words[i]
				if bound == mod_var {
					if found_mi, has_m := ld_by_name[words[i]]; has_m {
						tmi = found_mi
					}
					break
				}
			}
			if tmi >= 0 {
				break
			}
		}
	}
	if tmi <= 0 || tmi >= len(ld_modules) || ld_modules[tmi].self_replaced || !ld_in_lib(ld_modules[tmi].path) {
		return 0
	}
	if ld_modules[tmi].uncond_defs[attr_id] {
		ld_modules[mi].used_hasattr_fold = true
		return 2
	}
	return 0
}

// sys.builtin_module_names of the runtime (runtime/rt_core_sys.inc, builtin_names): fixed, so a test of it is decided at compile time
LD_BUILTIN_MODULE_NAMES :: [?]string {
	"_abc", "_ast", "_asyncio", "_codecs", "_collections", "_contextvars", "_datetime", "_functools", "_imp", "_io", "_locale", "_opcode",
	"_operator", "_signal", "_sre", "_stat", "_string", "_suggestions", "_symtable", "_sysconfig", "_thread", "_tokenize", "_tracemalloc",
	"_types", "_typing", "_warnings", "_weakref", "atexit", "builtins", "errno", "faulthandler", "gc", "itertools", "marshal", "posix", "pwd",
	"sys", "time",
}

// Is n `sys.builtin_module_names`, or a module-level name that the module assigns that value (os.py: `_names = sys.builtin_module_names`)?
ld_is_builtin_names :: proc(mi: int, n: u32) -> bool {
	nd := nodes[n]
	if nd.kind == .Attribute {
		return nodes[nd.a].kind == .Name && intern_get(nodes[nd.a].a) == "sys" && intern_get(nd.b) == "builtin_module_names"
	}
	if nd.kind != .Name {
		return false
	}
	found := false
	for s in list_get(nodes[ld_modules[mi].root].a) {
		sn := nodes[s]
		if sn.kind == .Assign && nodes[sn.a].kind == .Name && nodes[sn.a].a == nd.a {
			value := nodes[sn.b]
			if found || value.kind != .Attribute || !ld_is_builtin_names(mi, sn.b) {
				return false
			}
			found = true
		}
	}
	return found
}

// A CPython Lib module that picks its platform code with `'posix' in _names` (os.py): 1 the test is false, 2 it is true, 0 not this form.
// The names are those of the runtime's sys.builtin_module_names, so the answer is what the test gives when the program runs.
ld_names_guard :: proc(mi: int, cond: u32) -> int {
	if cached, known := ld_guard_cache[cond]; known {
		return cached
	}
	result := 0
	nd := nodes[cond]
	if nd.kind == .Compare && nodes[nd.a].kind == .Str_Lit && ld_in_lib(ld_modules[mi].path) {
		words := list_get(nd.b)
		if len(words) == 2 && (words[0] == u32(Op.In) || words[0] == u32(Op.Not_In)) && ld_is_builtin_names(mi, words[1]) {
			present := false
			text := intern_get(nodes[nd.a].a)
			for name in LD_BUILTIN_MODULE_NAMES {
				if name == text {
					present = true
				}
			}
			result = 1
			if (words[0] == u32(Op.In)) == present {
				result = 2
			}
		}
	}
	if result == 0 && ld_in_lib(ld_modules[mi].path) {
		result = ld_exists_eval(mi, cond)
	}
	ld_guard_cache[cond] = result
	return result
}

// ---------------------------------------------------------------------------
// The globals() idioms of os.py, decided at compile time (docs/GAPS.md)
// ---------------------------------------------------------------------------

ld_is_globals_call :: proc(n: u32) -> bool {
	nd := nodes[n]
	if nd.kind == .Call && nd.c == 0 && nodes[nd.a].kind == .Name && intern_get(nodes[nd.a].a) == "globals" && len(list_get(nd.b)) == 0 {
		return true
	}
	if nd.kind == .Attribute && intern_get(nd.b) == "__dict__" && nodes[nd.a].kind == .Call && nodes[nodes[nd.a].a].kind == .Name && strings.has_prefix(intern_get(nodes[nodes[nd.a].a].a), "__canopy_getmod_") {
		return true
	}
	return false
}

// The `def name` statement among the statements, looking into `if` blocks; 0 when there is none.
ld_find_def :: proc(stmts: []u32, name: u32) -> u32 {
	for s in stmts {
		nd := nodes[s]
		#partial switch nd.kind {
		case .Func_Def:
			if nd.a == name {
				return s
			}
		case .If:
			if f := ld_find_def(list_get(nd.b), name); f != 0 {
				return f
			}
			if f := ld_find_def(list_get(nd.c), name); f != 0 {
				return f
			}
		}
	}
	return 0
}

// Does the statement list assign `name = globals()` (also inside `if` blocks)?
ld_has_globals_alias :: proc(stmts: []u32, name: u32) -> bool {
	for s in stmts {
		nd := nodes[s]
		#partial switch nd.kind {
		case .Assign:
			if nodes[nd.a].kind == .Name && nodes[nd.a].a == name && ld_is_globals_call(nd.b) {
				return true
			}
		case .If:
			if ld_has_globals_alias(list_get(nd.b), name) || ld_has_globals_alias(list_get(nd.c), name) {
				return true
			}
		}
	}
	return false
}

// os.py: `def _exists(name): return name in globals()`. Is the callee such a function of the module?
ld_is_exists_pred :: proc(mi: int, callee: u32) -> bool {
	if nodes[callee].kind != .Name {
		return false
	}
	fn := ld_find_def(list_get(nodes[ld_modules[mi].root].a), nodes[callee].a)
	if fn == 0 {
		fn = ld_find_def(list_get(nodes[ld_modules[mi].root].a), ld_mangle(mi, nodes[callee].a))
	}
	if fn == 0 {
		return false
	}
	params := list_get(nodes[fn].b)
	body := list_get(nodes[fn].c)
	if len(params) != 3 || len(body) != 1 || nodes[body[0]].kind != .Return || nodes[body[0]].a == 0 {
		return false
	}
	cmp := nodes[nodes[body[0]].a]
	if cmp.kind != .Compare || nodes[cmp.a].kind != .Name || nodes[cmp.a].a != params[0] {
		return false
	}
	words := list_get(cmp.b)
	return len(words) == 2 && words[0] == u32(Op.In) && ld_is_globals_call(words[1])
}

ld_exists_name :: proc(mi: int, name: u32) -> bool {
	if ld_modules[mi].native_absent[name] {
		return ld_modules[mi].native_names[name]
	}
	return ld_modules[mi].defined[name] || ld_modules[mi].native_names[name]
}

// `from <module> import attr as bound` of a native module that has no attribute `attr`: the name stays unbound (the statement raises ImportError).
ld_note_native_from :: proc(mi: int, module: u32, attr: u32, bound: u32) {
	text := intern_get(module)
	if text == "math" || !ld_native_text(text) || !native_module_known(text) {
		return
	}
	nm := NATIVE_MODULES[native_find(text)]
	attr_text := intern_get(attr)
	for e in nm.exports {
		if e == attr_text {
			return
		}
	}
	for e in nm.hidden {
		if e == attr_text {
			return
		}
	}
	ld_modules[mi].native_absent[bound] = true
}

// A condition made of `_exists("literal")`, `not`, `and` and `or`: 1 false, 2 true, 0 anything else (the value depends on the run).
ld_exists_eval :: proc(mi: int, cond: u32) -> int {
	nd := nodes[cond]
	#partial switch nd.kind {
	case .Call:
		args := list_get(nd.b)
		if len(args) == 1 && nd.c == 0 && nodes[args[0]].kind == .Str_Lit && ld_is_exists_pred(mi, nd.a) {
			return 2 if ld_exists_name(mi, nodes[args[0]].a) else 1
		}
	case .Unary:
		if nd.op == .Not {
			if v := ld_exists_eval(mi, nd.a); v != 0 {
				return 3 - v
			}
		}
	case .Bool_Op:
		left := ld_exists_eval(mi, nd.a)
		if nd.op == .And {
			if left == 1 {
				return 1
			}
			if left == 2 {
				return ld_exists_eval(mi, nd.b)
			}
		} else {
			if left == 2 {
				return 2
			}
			if left == 1 {
				return ld_exists_eval(mi, nd.b)
			}
		}
	}
	return 0
}

Ld_Globals_Helper :: struct {
	ok:  bool,
	g:   u32, // `_globals`, the name assigned `globals()`
	h:   u32, // `_have_functions`
	set: u32, // `_set`
}

// `a in b` with two names: a, b.
ld_in_names :: proc(n: u32) -> (u32, u32, bool) {
	nd := nodes[n]
	if nd.kind != .Compare || nodes[nd.a].kind != .Name {
		return 0, 0, false
	}
	words := list_get(nd.b)
	if len(words) != 2 || words[0] != u32(Op.In) || nodes[words[1]].kind != .Name {
		return 0, 0, false
	}
	return nodes[nd.a].a, nodes[words[1]].a, true
}

// os.py: `_globals = globals()` and `def _add(str, fn): if (fn in _globals) and (str in _have_functions): _set.add(_globals[fn])`, called with two
// literals at module level. The call is decided at compile time: it adds the module's `fn` to the set when the module binds it and `str` is in the list.
ld_globals_helper :: proc(mi: int, fname: u32) -> Ld_Globals_Helper {
	h: Ld_Globals_Helper
	name_key := u64(mi + 1) << 32 | u64(fname)
	if cached, known := ld_helper_cache[name_key]; known {
		return cached
	}
	stmts := list_get(nodes[ld_modules[mi].root].a)
	fn := ld_find_def(stmts, fname)
	if fn == 0 {
		fn = ld_find_def(stmts, ld_closure_target(stmts, fname))
	}
	if fn == 0 {
		return h
	}
	cache_key := u64(fn)
	if cached, known := ld_helper_cache[cache_key]; known {
		ld_helper_cache[name_key] = cached
		return cached
	}
	params := list_get(nodes[fn].b)
	body := list_get(nodes[fn].c)
	if (len(params) != 6 && len(params) != 9) || len(body) != 1 || nodes[body[0]].kind != .If || nodes[body[0]].c != 0 {
		return h
	}
	st := nodes[body[0]]
	cond := nodes[st.a]
	if cond.kind != .Bool_Op || cond.op != .And {
		return h
	}
	key, g_name, ok1 := ld_in_names(cond.a)
	text, h_name, ok2 := ld_in_names(cond.b)
	if !ok1 || !ok2 || key != params[len(params) - 3] || text != params[len(params) - 6] {
		return h
	}
	then := list_get(st.b)
	if len(then) != 1 || nodes[then[0]].kind != .Expr_Stmt {
		return h
	}
	call := nodes[nodes[then[0]].a]
	if call.kind != .Call || nodes[call.a].kind != .Attribute || intern_get(nodes[call.a].b) != "add" || nodes[nodes[call.a].a].kind != .Name {
		return h
	}
	args := list_get(call.b)
	if len(args) != 1 || nodes[args[0]].kind != .Subscript || nodes[nodes[args[0]].a].kind != .Name || nodes[nodes[args[0]].a].a != g_name {
		return h
	}
	if !ld_has_globals_alias(stmts, g_name) {
		return h
	}
	nodes[fn].c = list_add([]u32{node_add(Node{kind = .Pass, pos = nodes[fn].pos})})
	h = Ld_Globals_Helper{ok = true, g = g_name, h = h_name, set = nodes[nodes[call.a].a].a}
	ld_helper_cache[cache_key] = h
	ld_helper_cache[name_key] = h
	return h
}

// The statement `_add("HAVE_X", "name")` of a Lib module whose helper is the one above: it becomes `if "HAVE_X" in _have_functions: _set.add(name)`
// when the module binds `name` here, else it does nothing.
ld_globals_helper_call :: proc(ctx: Ld_Ctx, s: u32) -> bool {
	if ctx.func != 0 || !ld_in_lib(ld_modules[ctx.mi].path) {
		return false
	}
	call := nodes[nodes[s].a]
	if call.kind != .Call || nodes[call.a].kind != .Name || call.c != 0 {
		return false
	}
	args := list_get(call.b)
	if len(args) != 2 || nodes[args[0]].kind != .Str_Lit || nodes[args[1]].kind != .Str_Lit {
		return false
	}
	h := ld_globals_helper(ctx.mi, nodes[call.a].a)
	if !h.ok {
		return false
	}
	pos := nodes[s].pos
	if !ld_exists_name(ctx.mi, nodes[args[1]].a) {
		nodes[s] = Node{kind = .Pass, pos = pos}
		return true
	}
	name_node := node_add(Node{kind = .Name, pos = pos, a = nodes[args[1]].a})
	set_node := node_add(Node{kind = .Name, pos = pos, a = h.set})
	add_attr := node_add(Node{kind = .Attribute, pos = pos, a = set_node, b = intern("add")})
	add_call := node_add(Node{kind = .Call, pos = pos, a = add_attr, b = list_add([]u32{name_node})})
	stmt := node_add(Node{kind = .Expr_Stmt, pos = pos, a = add_call})
	list_node := node_add(Node{kind = .Name, pos = pos, a = h.h})
	cond := node_add(Node{kind = .Compare, pos = pos, a = args[0], b = list_add([]u32{u32(Op.In), list_node})})
	nodes[s] = Node{kind = .If, pos = pos, a = cond, b = list_add([]u32{stmt})}
	ld_scan_stmt(ctx, s)
	return true
}

// A `def` inside an `if` block is hoisted by the parser: `name = __canopy_closure(__canopy_cdefN_name, ...)` binds the name. The hoisted function's
// name, or 0 when the statements do not bind `name` that way.
ld_closure_target :: proc(stmts: []u32, name: u32) -> u32 {
	for s in stmts {
		nd := nodes[s]
		#partial switch nd.kind {
		case .Assign:
			if nodes[nd.a].kind == .Name && nodes[nd.a].a == name && nodes[nd.b].kind == .Call && nodes[nodes[nd.b].a].kind == .Name &&
			   intern_get(nodes[nodes[nd.b].a].a) == "__canopy_closure" {
				args := list_get(nodes[nd.b].b)
				if len(args) > 0 && nodes[args[0]].kind == .Name {
					return nodes[args[0]].a
				}
			}
		case .If:
			if t := ld_closure_target(list_get(nd.b), name); t != 0 {
				return t
			}
			if t := ld_closure_target(list_get(nd.c), name); t != 0 {
				return t
			}
		}
	}
	return 0
}

ld_find_alias_user :: proc(mi: int, stmts: []u32, g: u32) -> bool {
	for s in stmts {
		nd := nodes[s]
		#partial switch nd.kind {
		case .Func_Def:
			if (len(list_get(nd.b)) == 6 || len(list_get(nd.b)) == 9) && ld_globals_helper(mi, nd.a).g == g {
				return true
			}
		case .If:
			if ld_find_alias_user(mi, list_get(nd.b), g) || ld_find_alias_user(mi, list_get(nd.c), g) {
				return true
			}
		}
	}
	return false
}

// Is `name` the `_globals` or the helper function of such a module? Then `_globals = globals()` and `del _globals` / `del _add` do nothing.
ld_is_helper_name :: proc(mi: int, name: u32) -> bool {
	if ld_globals_helper(mi, name).ok {
		return true
	}
	return ld_find_alias_user(mi, list_get(nodes[ld_modules[mi].root].a), name)
}

ld_globals_alias_assign :: proc(ctx: Ld_Ctx, s: u32) -> bool {
	nd := nodes[s]
	if ctx.func != 0 || len(list_get(nd.c)) != 0 || nodes[nd.a].kind != .Name || !ld_in_lib(ld_modules[ctx.mi].path) {
		return false
	}
	stmts := list_get(nodes[ld_modules[ctx.mi].root].a)
	name := nodes[nd.a].a
	if ld_is_globals_call(nd.b) {
		if !ld_find_alias_user(ctx.mi, stmts, name) {
			return false
		}
	} else if ld_closure_target(stmts, name) == 0 || nodes[nd.b].kind != .Call || !ld_globals_helper(ctx.mi, name).ok {
		// `_add = __canopy_closure(...)` is the parser's form of the `def _add` of an if block: no function is made when every call is decided here
		return false
	}
	nodes[s] = Node{kind = .Pass, pos = nd.pos}
	return true
}

ld_globals_helper_del :: proc(ctx: Ld_Ctx, s: u32) -> bool {
	if ctx.func != 0 || !ld_in_lib(ld_modules[ctx.mi].path) {
		return false
	}
	targets := list_get(nodes[s].a)
	if len(targets) == 0 {
		return false
	}
	for t in targets {
		if nodes[t].kind != .Name || !ld_is_helper_name(ctx.mi, nodes[t].a) {
			return false
		}
	}
	nodes[s] = Node{kind = .Pass, pos = nodes[s].pos}
	return true
}

// ---------------------------------------------------------------------------
// Loading: parse a module and scan what it imports and references
// ---------------------------------------------------------------------------

ld_enter :: proc(mi: int) -> (saved_source: []byte, saved_path: string, saved_cur: int) {
	saved_source = source
	saved_path = source_path
	saved_cur = ld_cur
	source = ld_modules[mi].data
	source_path = ld_modules[mi].path
	ld_cur = mi
	return
}

ld_leave :: proc(saved_source: []byte, saved_path: string, saved_cur: int) {
	source = saved_source
	source_path = saved_path
	ld_cur = saved_cur
}

// Parse the file of a module found by the search; `pos` is the import that asked for it (a position in the importer).
ld_register :: proc(name_id: u32, f: Ld_Found, parent: int, pos: u32) -> int {
	idx := len(ld_modules)
	rec := ld_new_module(name_id, f, parent)
	if ld_cur >= 0 {
		line, col := line_col(pos)
		rec.from_mod = ld_cur
		rec.from_path = ld_modules[ld_cur].path
		rec.from_line = line
		rec.from_col = col + 1
	}
	if f.kind == .Namespace {
		rec.root = node_add(Node{kind = .Module})
		rec.node_end = u32(len(nodes))
		append(&ld_modules, rec)
		ld_by_name[name_id] = idx
		return idx
	}

	pf, have_pf := ld_preparsed[f.path]
	data: []byte
	if have_pf {
		if pf.err_is_read {
			fatal(pos, "import of '%s' is not supported: cannot read module '%s' (%s)", intern_get(name_id), intern_get(name_id), f.path)
		}
		data = pf.data
	} else if f.kind == .Cffi_Ext || f.kind == .Cffi_Lib {
		src_text := ld_cffi_ext_source(intern_get(name_id), f.path) if f.kind == .Cffi_Ext else ld_cffi_lib_source(intern_get(name_id))
		data = make([]byte, len(src_text))
		copy(data, src_text)
	} else {
		read_err: os.Error
		data, read_err = os.read_entire_file(f.path, context.allocator)
		if read_err != nil {
			fatal(pos, "import of '%s' is not supported: cannot read module '%s' (%s)", intern_get(name_id), intern_get(name_id), f.path)
		}
	}
	rec.data = data
	progress_file(f.path)
	append(&ld_modules, rec)
	ld_by_name[name_id] = idx

	saved_source := source
	saved_path := source_path
	saved_root := module_root
	saved_cur := ld_cur
	source = data
	source_path = f.path
	source_is_combined = false
	ld_cur = idx
	if have_pf {
		if pf.has_err {
			fatal(pf.err_pos, "%s", pf.err_msg)
		}
		module_root = fe_merge_parsed_file(pf)
	} else {
		check_source_bytes(data)
		tokens = lex(data)
		parse()
	}
	if ld_in_lib(f.path) {
		ld_expand_makecodes(module_root)
		ld_expand_global_enum(module_root, intern_get(name_id))
		ld_declare_lib_func_globals(module_root)
		if intern_get(name_id) == "importlib._bootstrap" {
			ld_expand_importlib_bootstrap(module_root)
		}
		if intern_get(name_id) == "importlib" {
			ld_expand_importlib_init(module_root)
		}
		if intern_get(name_id) == "importlib.metadata" {
			ld_expand_importlib_metadata(module_root)
		}
		if intern_get(name_id) == "sqlite3" {
			// Connection.iterdump() in runtime/rt_core_sqlite3.inc dynamically imports `sqlite3.dump._iterdump`.
			// Preload it statically so standalone binaries work on any host without CPython's Lib/ on disk.
			stmts := list_get(nodes[module_root].a)
			out := make([dynamic]u32, 0, len(stmts) + 3, context.temp_allocator)
			for s in stmts {
				append(&out, s)
			}
			dump_alias := intern("__canopy_sqlite3_dump")
			append(&out, node_add(Node{kind = .Import, pos = 0, a = list_add([]u32{intern("sqlite3.dump"), dump_alias})}))
			iterdump_fn := node_add(Node{kind = .Attribute, pos = 0, a = node_add(Node{kind = .Name, pos = 0, a = dump_alias}), b = intern("_iterdump")})
			append(&out, node_add(Node{kind = .Expr_Stmt, pos = 0, a = iterdump_fn}))
			iterdump_ref := node_add(Node{kind = .Attribute, pos = 0, a = node_add(Node{kind = .Name, pos = 0, a = dump_alias}), b = intern("__dict__")})
			append(&out, node_add(Node{kind = .Expr_Stmt, pos = 0, a = iterdump_ref}))
			nodes[module_root].a = list_add(out[:])
		}
		if intern_get(name_id) == "encodings" {
			// encodings.search_function("utf-8") dynamically imports `encodings.utf_8`.
			// Preload it statically so standalone binaries resolve UTF-8 codecs without CPython's Lib/ on disk.
			stmts := list_get(nodes[module_root].a)
			out := make([dynamic]u32, 0, len(stmts) + 3, context.temp_allocator)
			for s in stmts {
				append(&out, s)
			}
			u8_alias := intern("__canopy_enc_utf_8")
			append(&out, node_add(Node{kind = .Import, pos = 0, a = list_add([]u32{intern("encodings.utf_8"), u8_alias})}))
			getreg_fn := node_add(Node{kind = .Attribute, pos = 0, a = node_add(Node{kind = .Name, pos = 0, a = u8_alias}), b = intern("getregentry")})
			append(&out, node_add(Node{kind = .Expr_Stmt, pos = 0, a = getreg_fn}))
			getreg_ref := node_add(Node{kind = .Attribute, pos = 0, a = node_add(Node{kind = .Name, pos = 0, a = u8_alias}), b = intern("__dict__")})
			append(&out, node_add(Node{kind = .Expr_Stmt, pos = 0, a = getreg_ref}))
			nodes[module_root].a = list_add(out[:])
		}
	}
	ld_modules[idx].root = module_root
	ld_modules[idx].node_end = u32(len(nodes))
	if ld_in_lib(f.path) {
		dels := make(map[u32]bool, 8, context.temp_allocator)
		for s in list_get(nodes[module_root].a) {
			sn := nodes[s]
			#partial switch sn.kind {
			case .Func_Def, .Class_Def:
				ld_modules[idx].uncond_defs[sn.a] = true
			case .Assign:
				if sn.c == 0 && nodes[sn.a].kind == .Name {
					ld_modules[idx].uncond_defs[nodes[sn.a].a] = true
				}
			case .Import_From:
				if intern_get(sn.a) != "__future__" {
					iwords := list_get(sn.b)
					for iw := 0; iw + 1 < len(iwords); iw += 2 {
						if intern_get(iwords[iw]) != "*" {
							ld_modules[idx].uncond_defs[iwords[iw + 1] if iwords[iw + 1] != 0 else iwords[iw]] = true
						}
					}
				}
			case .Del:
				for t in list_get(sn.a) {
					if nodes[t].kind == .Name {
						dels[nodes[t].a] = true
					}
				}
			}
		}
		for d in dels {
			delete_key(&ld_modules[idx].uncond_defs, d)
		}
	}
	ld_static_names(idx, nodes[module_root].a)
	if ld_in_lib(f.path) {
		ld_declare_lib_dead_names(idx)
	}
	source = saved_source
	source_path = saved_path
	module_root = saved_root
	ld_cur = saved_cur
	return idx
}

// Expand CPython Lib `def _makecodes(*names): ... globals().update(...); return items` followed by `OPCODES = _makecodes('A', 'B', ...)`.
ld_declare_lib_func_globals :: proc(root: u32) {
	stmts := list_get(nodes[root].a)
	top_def := make(map[u32]bool, 32, context.temp_allocator)
	add_target :: proc(t: u32, m: ^map[u32]bool) {
		if t == 0 {
			return
		}
		nd := nodes[t]
		#partial switch nd.kind {
		case .Name:
			m[nd.a] = true
		case .Starred:
			add_target(nd.a, m)
		case .Tuple_Display, .List_Display:
			for item in list_get(nd.a) {
				add_target(item, m)
			}
		}
	}
	collect_top :: proc(block: u32, m: ^map[u32]bool) {
		for s in list_get(block) {
			nd := nodes[s]
			#partial switch nd.kind {
			case .Func_Def, .Class_Def:
				m[nd.a] = true
			case .Assign:
				add_target(nd.a, m)
				for t in list_get(nd.c) {
					add_target(t, m)
				}
			case .Ann_Assign:
				add_target(nd.a, m)
			case .Aug_Assign:
				add_target(nd.a, m)
			case .Import:
				words := list_get(nd.a)
				for i := 0; i + 1 < len(words); i += 2 {
					nm := words[i + 1]
					if nm == 0 {
						text := intern_get(words[i])
						if dot := strings.index_byte(text, '.'); dot >= 0 {
							text = text[:dot]
						}
						nm = intern(text)
					}
					m[nm] = true
				}
			case .Import_From:
				if nd.d == 0 {
					names := list_get(nd.c)
					for i := 0; i + 1 < len(names); i += 2 {
						m[names[i + 1] if names[i + 1] != 0 else names[i]] = true
					}
				}
			case .If:
				collect_top(nd.b, m)
				collect_top(nd.c, m)
			case .While:
				collect_top(nd.b, m)
			case .For:
				add_target(nd.a, m)
				collect_top(nd.c, m)
				collect_top(nd.d, m)
			case .Try:
				for blk in ck_try_blocks(nd) {
					collect_top(blk, m)
				}
			}
		}
	}
	collect_top(nodes[root].a, &top_def)
	top_funcs := make(map[u32]bool, 16, context.temp_allocator)
	for s in stmts {
		if nodes[s].kind == .Func_Def {
			top_funcs[nodes[s].a] = true
		}
	}
	needed := make([dynamic]u32, 0, 8, context.temp_allocator)
	seen := make(map[u32]bool, 8, context.temp_allocator)
	lift_funcs := make(map[u32]bool, 4, context.temp_allocator)
	scan_target :: proc(t: u32, top_def: ^map[u32]bool, top_funcs: ^map[u32]bool, seen: ^map[u32]bool, needed: ^[dynamic]u32, lift_funcs: ^map[u32]bool) {
		if t == 0 {
			return
		}
		nd := nodes[t]
		#partial switch nd.kind {
		case .Name:
			if .Global_Target in nd.flags {
				if top_funcs[nd.a] {
					lift_funcs[nd.a] = true
				} else if !top_def[nd.a] && !seen[nd.a] {
					seen[nd.a] = true
					append(needed, nd.a)
				}
			}
		case .Starred:
			scan_target(nd.a, top_def, top_funcs, seen, needed, lift_funcs)
		case .Tuple_Display, .List_Display:
			for item in list_get(nd.a) {
				scan_target(item, top_def, top_funcs, seen, needed, lift_funcs)
			}
		}
	}
	scan_block :: proc(block: u32, top_def: ^map[u32]bool, top_funcs: ^map[u32]bool, seen: ^map[u32]bool, needed: ^[dynamic]u32, lift_funcs: ^map[u32]bool) {
		for s in list_get(block) {
			nd := nodes[s]
			#partial switch nd.kind {
			case .Assign:
				scan_target(nd.a, top_def, top_funcs, seen, needed, lift_funcs)
				for t in list_get(nd.c) {
					scan_target(t, top_def, top_funcs, seen, needed, lift_funcs)
				}
			case .Ann_Assign, .Aug_Assign:
				scan_target(nd.a, top_def, top_funcs, seen, needed, lift_funcs)
			case .Func_Def:
				scan_block(nd.c, top_def, top_funcs, seen, needed, lift_funcs)
			case .Class_Def:
				scan_block(nd.c, top_def, top_funcs, seen, needed, lift_funcs)
			case .If:
				scan_block(nd.b, top_def, top_funcs, seen, needed, lift_funcs)
				scan_block(nd.c, top_def, top_funcs, seen, needed, lift_funcs)
			case .While:
				scan_block(nd.b, top_def, top_funcs, seen, needed, lift_funcs)
			case .For:
				scan_target(nd.a, top_def, top_funcs, seen, needed, lift_funcs)
				scan_block(nd.c, top_def, top_funcs, seen, needed, lift_funcs)
				scan_block(nd.d, top_def, top_funcs, seen, needed, lift_funcs)
			case .Try:
				for blk in ck_try_blocks(nd) {
					scan_block(blk, top_def, top_funcs, seen, needed, lift_funcs)
				}
			}
		}
	}
	scan_block(nodes[root].a, &top_def, &top_funcs, &seen, &needed, &lift_funcs)
	if len(needed) == 0 && len(lift_funcs) == 0 {
		return
	}
	pos := nodes[root].pos
	out := make([dynamic]u32, 0, len(stmts) + len(needed) + len(lift_funcs), context.temp_allocator)
	for nm in needed {
		lhs := node_add(Node{kind = .Name, pos = pos, a = nm})
		ann := node_add(Node{kind = .Name, pos = pos, a = intern("object")})
		append(&out, node_add(Node{kind = .Ann_Assign, pos = pos, a = lhs, b = ann}))
	}
	for s in stmts {
		if nodes[s].kind == .Func_Def && lift_funcs[nodes[s].a] {
			assign := p_lift_def(s)
			append(&out, s)
			append(&out, assign)
			continue
		}
		append(&out, s)
	}
	nodes[root].a = list_add(out[:])
}

// Declare placeholders (`nm: object = None`) for names bound only inside statically-dead platform branches
// of a CPython Lib module (e.g. `if _MS_WINDOWS: import winreg` in importlib._bootstrap_external, or
// `if _mswindows: import msvcrt, _winapi` in subprocess) so unreachable Windows-only methods still type-check.
ld_declare_lib_dead_names :: proc(mi: int) {
	root := ld_modules[mi].root
	stmts := list_get(nodes[root].a)
	live_def := make(map[u32]bool, 32, context.temp_allocator)
	dead_list := make([dynamic]u32, 0, 16, context.temp_allocator)
	dead_seen := make(map[u32]bool, 16, context.temp_allocator)
	add_target :: proc(t: u32, m: ^map[u32]bool, out: ^[dynamic]u32, seen: ^map[u32]bool) {
		if t == 0 {
			return
		}
		nd := nodes[t]
		#partial switch nd.kind {
		case .Name:
			if m != nil {
				m[nd.a] = true
			} else if !seen[nd.a] {
				seen[nd.a] = true
				append(out, nd.a)
			}
		case .Starred:
			add_target(nd.a, m, out, seen)
		case .Tuple_Display, .List_Display:
			for item in list_get(nd.a) {
				add_target(item, m, out, seen)
			}
		}
	}
	collect :: proc(mi: int, block: u32, is_dead: bool, live: ^map[u32]bool, dead_out: ^[dynamic]u32, dead_seen: ^map[u32]bool) {
		m: ^map[u32]bool = nil if is_dead else live
		for s in list_get(block) {
			nd := nodes[s]
			#partial switch nd.kind {
			case .Func_Def, .Class_Def:
				if m != nil {
					m[nd.a] = true
				} else if !dead_seen[nd.a] {
					dead_seen[nd.a] = true
					append(dead_out, nd.a)
				}
			case .Assign:
				add_target(nd.a, m, dead_out, dead_seen)
				for t in list_get(nd.c) {
					add_target(t, m, dead_out, dead_seen)
				}
			case .Ann_Assign, .Aug_Assign:
				add_target(nd.a, m, dead_out, dead_seen)
			case .Import:
				words := list_get(nd.a)
				for i := 0; i + 1 < len(words); i += 2 {
					nm := words[i + 1]
					if nm == 0 {
						text := intern_get(words[i])
						if dot := strings.index_byte(text, '.'); dot >= 0 {
							text = text[:dot]
						}
						nm = intern(text)
					}
					if m != nil {
						m[nm] = true
					} else if !dead_seen[nm] {
						dead_seen[nm] = true
						append(dead_out, nm)
					}
				}
			case .Import_From:
				if nd.d == 0 {
					names := list_get(nd.c)
					for i := 0; i + 1 < len(names); i += 2 {
						nm := names[i + 1] if names[i + 1] != 0 else names[i]
						if m != nil {
							m[nm] = true
						} else if !dead_seen[nm] {
							dead_seen[nm] = true
							append(dead_out, nm)
						}
					}
				}
			case .If:
				if is_dead {
					collect(mi, nd.b, true, live, dead_out, dead_seen)
					collect(mi, nd.c, true, live, dead_out, dead_seen)
				} else {
					switch ld_main_guard(mi, nd.a) {
					case 1:
						collect(mi, nd.b, true, live, dead_out, dead_seen)
						collect(mi, nd.c, false, live, dead_out, dead_seen)
					case 2:
						collect(mi, nd.b, false, live, dead_out, dead_seen)
						collect(mi, nd.c, true, live, dead_out, dead_seen)
					case:
						collect(mi, nd.b, false, live, dead_out, dead_seen)
						collect(mi, nd.c, false, live, dead_out, dead_seen)
					}
				}
			case .While:
				collect(mi, nd.b, is_dead, live, dead_out, dead_seen)
			case .For:
				add_target(nd.a, m, dead_out, dead_seen)
				collect(mi, nd.c, is_dead, live, dead_out, dead_seen)
				collect(mi, nd.d, is_dead, live, dead_out, dead_seen)
			case .Try:
				when ODIN_OS != .Windows {
					tbody := list_get(nd.a)
					if len(tbody) == 1 && nodes[tbody[0]].kind == .Import {
						words := list_get(nodes[tbody[0]].a)
						if len(words) == 2 {
							mn := intern_get(words[0])
							if mn == "msvcrt" || mn == "winreg" || mn == "_winapi" || mn == "nt" {
								collect(mi, nd.a, true, live, dead_out, dead_seen)
								for h in list_get(nd.b) {
									collect(mi, nodes[h].c, is_dead, live, dead_out, dead_seen)
								}
								collect(mi, nd.c, true, live, dead_out, dead_seen)
								collect(mi, nd.d, is_dead, live, dead_out, dead_seen)
								break
							}
						}
					}
				}
				for blk in ck_try_blocks(nd) {
					collect(mi, blk, is_dead, live, dead_out, dead_seen)
				}
			}
		}
	}
	collect(mi, nodes[root].a, false, &live_def, &dead_list, &dead_seen)
	needed := make([dynamic]u32, 0, len(dead_list), context.temp_allocator)
	for nm in dead_list {
		if !live_def[nm] {
			append(&needed, nm)
		}
	}
	if len(needed) == 0 {
		return
	}
	pos := nodes[root].pos
	out := make([dynamic]u32, 0, len(stmts) + len(needed), context.temp_allocator)
	for nm in needed {
		lhs := node_add(Node{kind = .Name, pos = pos, a = nm})
		ann := node_add(Node{kind = .Name, pos = pos, a = intern("object")})
		rhs := node_add(Node{kind = .None_Lit, pos = pos})
		append(&out, node_add(Node{kind = .Ann_Assign, pos = pos, a = lhs, b = ann, c = rhs}))
		ld_modules[mi].defined[nm] = true
	}
	for s in stmts {
		append(&out, s)
	}
	nodes[root].a = list_add(out[:])
	ld_modules[mi].node_end = u32(len(nodes))
}

// Expand CPython Lib `def _makecodes(*names): ... globals().update(...); return items` followed by `OPCODES = _makecodes('A', 'B', ...)`.
ld_expand_importlib_bootstrap :: proc(root: u32) {
	stmts := list_get(nodes[root].a)
	out := make([dynamic]u32, 0, len(stmts), context.temp_allocator)
	for s in stmts {
		nd := nodes[s]
		if nd.kind == .Assign && nd.c == 0 && nodes[nd.a].kind == .Name && nodes[nd.b].kind == .None_Lit {
			nm := intern_get(nodes[nd.a].a)
			if nm == "_thread" || nm == "_warnings" || nm == "_weakref" {
				imp_list := list_add([]u32{nodes[nd.a].a, 0})
				append(&out, node_add(Node{kind = .Import, pos = nd.pos, a = imp_list}))
				continue
			}
		}
		if nd.kind == .Func_Def && intern_get(nd.a) == "_setup" {
			body := list_get(nd.c)
			nbody := make([dynamic]u32, 0, len(body) + 1, context.temp_allocator)
			for bs in body {
				append(&nbody, bs)
			}
			pos := nd.pos
			sys_n := node_add(Node{kind = .Name, pos = pos, a = intern("sys")})
			mp := node_add(Node{kind = .Attribute, pos = pos, a = sys_n, b = intern("meta_path")})
			cond := node_add(Node{kind = .Unary, pos = pos, op = .Not, a = mp})
			mp2 := node_add(Node{kind = .Attribute, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("sys")}), b = intern("meta_path")})
			app := node_add(Node{kind = .Attribute, pos = pos, a = mp2, b = intern("append")})
			bi := node_add(Node{kind = .Name, pos = pos, a = intern("BuiltinImporter")})
			call := node_add(Node{kind = .Call, pos = pos, a = app, b = list_add([]u32{bi})})
			if_stmt := node_add(Node{kind = .If, pos = pos, a = cond, b = list_add([]u32{node_add(Node{kind = .Expr_Stmt, pos = pos, a = call})})})
			append(&nbody, if_stmt)
			nodes[s].c = list_add(nbody[:])
		}
		append(&out, s)
	}
	nodes[root].a = list_add(out[:])
}

// Register MetadataPathFinder on sys.meta_path when importlib.metadata loads, so
// importlib.metadata.version()/distributions() work without pulling importlib._bootstrap_external.
ld_expand_importlib_metadata :: proc(root: u32) {
	stmts := list_get(nodes[root].a)
	out := make([dynamic]u32, 0, len(stmts) + 1, context.temp_allocator)
	for s in stmts {
		append(&out, s)
	}
	pos := nodes[stmts[len(stmts) - 1]].pos if len(stmts) > 0 else u32(0)
	mpf := node_add(Node{kind = .Name, pos = pos, a = intern("MetadataPathFinder")})
	mp := node_add(Node{kind = .Attribute, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("sys")}), b = intern("meta_path")})
	cond := node_add(Node{kind = .Compare, pos = pos, a = mpf, b = list_add([]u32{u32(Op.Not_In), mp})})
	mp2 := node_add(Node{kind = .Attribute, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("sys")}), b = intern("meta_path")})
	app := node_add(Node{kind = .Attribute, pos = pos, a = mp2, b = intern("append")})
	call := node_add(Node{kind = .Call, pos = pos, a = app, b = list_add([]u32{node_add(Node{kind = .Name, pos = pos, a = intern("MetadataPathFinder")})})})
	append(&out, node_add(Node{kind = .If, pos = pos, a = cond, b = list_add([]u32{node_add(Node{kind = .Expr_Stmt, pos = pos, a = call})})}))
	nodes[root].a = list_add(out[:])
}

ld_expand_importlib_init :: proc(root: u32) {
	stmts := list_get(nodes[root].a)
	for s in stmts {
		nd := nodes[s]
		if nd.kind == .Func_Def && intern_get(nd.a) == "import_module" {
			body := list_get(nd.c)
			if len(body) == 0 {
				break
			}
			last_idx := len(body) - 1
			last_stmt := body[last_idx]
			if nodes[last_stmt].kind != .Return {
				break
			}
			pos := nodes[last_stmt].pos
			// Wrap `return _bootstrap._gcd_import(name[level:], package, level)` so that when sys.path_hooks is empty,
			// a ModuleNotFoundError falls back to Canopy's __import__(abs_name, None, None, ("_",), 0) -> rt_mod_run_lazy / ev_dyn_import
			// without pulling all of importlib._bootstrap_external into every binary that imports importlib.
			ph := node_add(Node{kind = .Attribute, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("sys")}), b = intern("path_hooks")})
			no_hooks := node_add(Node{kind = .Unary, pos = pos, op = .Not, a = ph})
			lvl_gt0 := node_add(Node{kind = .Compare, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("level")}), b = list_add([]u32{u32(Op.Gt), node_add(Node{kind = .Int_Lit, pos = pos, a = 0})})})
			slice_nd := node_add(Node{kind = .Slice, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("level")}), b = 0, c = 0})
			name_tail := node_add(Node{kind = .Subscript, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("name")}), b = slice_nd})
			res_call := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Attribute, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("_bootstrap")}), b = intern("_resolve_name")}), b = list_add([]u32{name_tail, node_add(Node{kind = .Name, pos = pos, a = intern("package")}), node_add(Node{kind = .Name, pos = pos, a = intern("level")})})})
			abs_expr := node_add(Node{kind = .If_Exp, pos = pos, a = lvl_gt0, b = res_call, c = node_add(Node{kind = .Name, pos = pos, a = intern("name")})})
			fl_tup := node_add(Node{kind = .Tuple_Display, pos = pos, a = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = pos, a = intern("_")})})})
			imp_call := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("__canopy_import")}), b = list_add([]u32{abs_expr, node_add(Node{kind = .None_Lit, pos = pos}), node_add(Node{kind = .None_Lit, pos = pos}), fl_tup, node_add(Node{kind = .Int_Lit, pos = pos, a = 0})})})
			inner_handler := node_add(Node{kind = .Except_Handler, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("ModuleNotFoundError")}), c = list_add([]u32{node_add(Node{kind = .Pass, pos = pos})})})
			inner_try := node_add(Node{kind = .Try, pos = pos, a = list_add([]u32{node_add(Node{kind = .Return, pos = pos, a = imp_call})}), b = list_add([]u32{inner_handler})})
			if_fb := node_add(Node{kind = .If, pos = pos, a = no_hooks, b = list_add([]u32{inner_try})})
			outer_handler := node_add(Node{kind = .Except_Handler, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("ModuleNotFoundError")}), c = list_add([]u32{if_fb, node_add(Node{kind = .Raise, pos = pos})})})
			outer_try := node_add(Node{kind = .Try, pos = pos, a = list_add([]u32{last_stmt}), b = list_add([]u32{outer_handler})})
			nbody := make([dynamic]u32, 0, len(body), context.temp_allocator)
			for i := 0; i < last_idx; i += 1 {
				append(&nbody, body[i])
			}
			append(&nbody, outer_try)
			nodes[s].c = list_add(nbody[:])
			break
		}
	}
}

ld_expand_makecodes :: proc(root: u32) {
	stmts := list_get(nodes[root].a)
	helpers := make(map[u32]bool, 4, context.temp_allocator)
	for s in stmts {
		nd := nodes[s]
		if nd.kind != .Func_Def {
			continue
		}
		for bs in list_get(nd.c) {
			bnd := nodes[bs]
			if bnd.kind != .Expr_Stmt {
				continue
			}
			call := nodes[bnd.a]
			if call.kind != .Call || nodes[call.a].kind != .Attribute || intern_get(nodes[call.a].b) != "update" {
				continue
			}
			recv := nodes[nodes[call.a].a]
			if recv.kind == .Call && nodes[recv.a].kind == .Name && intern_get(nodes[recv.a].a) == "globals" {
				nodes[bs] = Node{kind = .Pass, pos = bnd.pos}
				helpers[nd.a] = true
			}
		}
	}
	if len(helpers) == 0 {
		return
	}
	out := make([dynamic]u32, 0, len(stmts) + 64)
	for s in stmts {
		append(&out, s)
		nd := nodes[s]
		if nd.kind == .Assign && nd.c == 0 && nodes[nd.a].kind == .Name && nodes[nd.b].kind == .Call && nodes[nodes[nd.b].a].kind == .Name && helpers[nodes[nodes[nd.b].a].a] {
			args := list_get(nodes[nd.b].b)
			all_str := len(args) > 0
			for a in args {
				if nodes[a].kind != .Str_Lit {
					all_str = false
					break
				}
			}
			if all_str {
				for a, i in args {
					nm := intern(intern_get(nodes[a].a))
					sub := node_add(Node{kind = .Subscript, pos = nd.pos, a = node_add(Node{kind = .Name, pos = nd.pos, a = nodes[nd.a].a}), b = p_int_node(nd.pos, i64(i))})
					append(&out, node_add(Node{kind = .Assign, pos = nd.pos, a = node_add(Node{kind = .Name, pos = nd.pos, a = nm}), b = sub}))
				}
			}
		}
	}
	nodes[root].a = list_add(out[:])
}

ld_collect_ns_target :: proc(t: u32, members: ^[dynamic]u32, seen: ^map[u32]bool) {
	nd := nodes[t]
	if nd.kind == .Subscript && nodes[nd.a].kind == .Name && strings.has_prefix(intern_get(nodes[nd.a].a), "__canopy_ns") && nodes[nd.b].kind == .Str_Lit {
		key := intern_get(nodes[nd.b].a)
		if len(key) > 0 && !strings.has_prefix(key, "_") {
			id := intern(key)
			if !seen[id] {
				seen[id] = true
				append(members, id)
			}
		}
	}
}

ld_is_global_enum_call :: proc(e: u32) -> bool {
	cur := e
	for cur != 0 && nodes[cur].kind == .Call {
		callee := nodes[nodes[cur].a]
		if callee.kind == .Name && intern_get(callee.a) == "global_enum" {
			return true
		}
		if callee.kind == .Attribute && intern_get(callee.b) == "global_enum" {
			return true
		}
		args := list_get(nodes[cur].b)
		if len(args) != 1 {
			break
		}
		cur = args[0]
	}
	return false
}

// Expand CPython Lib `@enum.global_enum` classes: register the module in `sys.modules` before the decorator runs,
// and emit `<M> = <Cls>.<M>` module-level bindings so static name resolution finds exported enum members.
// Also expand `Cls = enum.Enum('Cls', 'M1 M2', ...)` followed by `globals().update(Cls.__members__)` (e.g. `Lib/plistlib.py`).
ld_expand_global_enum :: proc(root: u32, mod_name: string) {
	stmts := list_get(nodes[root].a)
	has_any := false
	has_convert := false
	is_enum_ctor_name :: proc(s: string) -> bool {
		return s == "Enum" || s == "IntEnum" || s == "StrEnum" || s == "Flag" || s == "IntFlag"
	}
	is_globals_members_update :: proc(s: u32) -> (u32, bool) {
		nd := nodes[s]
		if nd.kind != .Expr_Stmt {
			return 0, false
		}
		call := nodes[nd.a]
		if call.kind != .Call {
			return 0, false
		}
		upd := nodes[call.a]
		if upd.kind != .Attribute || intern_get(upd.b) != "update" {
			return 0, false
		}
		gcall := nodes[upd.a]
		if gcall.kind != .Call || nodes[gcall.a].kind != .Name || intern_get(nodes[gcall.a].a) != "globals" {
			return 0, false
		}
		args := list_get(call.b)
		if len(args) != 1 || nodes[args[0]].kind != .Attribute || intern_get(nodes[args[0]].b) != "__members__" {
			return 0, false
		}
		owner := nodes[nodes[args[0]].a]
		if owner.kind != .Name {
			return 0, false
		}
		return owner.a, true
	}
	collect_enum_call_members :: proc(rhs_idx: u32) -> ([dynamic]u32, bool) {
		rhs := nodes[rhs_idx]
		if rhs.kind != .Call {
			return nil, false
		}
		callee := nodes[rhs.a]
		ok_ctor := false
		if callee.kind == .Name && is_enum_ctor_name(intern_get(callee.a)) {
			ok_ctor = true
		} else if callee.kind == .Attribute && is_enum_ctor_name(intern_get(callee.b)) {
			ok_ctor = true
		}
		if !ok_ctor {
			return nil, false
		}
		args := list_get(rhs.b)
		if len(args) < 2 {
			return nil, false
		}
		names_nd := nodes[args[1]]
		members := make([dynamic]u32, 0, 8, context.temp_allocator)
		if names_nd.kind == .Str_Lit {
			raw := intern_get(names_nd.a)
			cleaned, _ := strings.replace_all(raw, ",", " ", context.temp_allocator)
			for tok in strings.fields(cleaned, context.temp_allocator) {
				if tok != "" {
					append(&members, intern(tok))
				}
			}
			return members, len(members) > 0
		}
		if names_nd.kind == .List_Display || names_nd.kind == .Tuple_Display {
			for it in list_get(names_nd.a) {
				ind := nodes[it]
				if ind.kind == .Str_Lit {
					append(&members, ind.a)
				} else if ind.kind == .Tuple_Display || ind.kind == .List_Display {
					pair := list_get(ind.a)
					if len(pair) >= 1 && nodes[pair[0]].kind == .Str_Lit {
						append(&members, nodes[pair[0]].a)
					}
				}
			}
			return members, len(members) > 0
		}
		return nil, false
	}
	is_convert_stmt :: proc(s: u32) -> (u32, u32, bool) {
		nd := nodes[s]
		if nd.kind != .Expr_Stmt {
			return 0, 0, false
		}
		call := nodes[nd.a]
		if call.kind != .Call {
			return 0, 0, false
		}
		callee := nodes[call.a]
		if callee.kind != .Attribute || intern_get(callee.b) != "_convert_" {
			return 0, 0, false
		}
		args := list_get(call.b)
		if len(args) < 2 || nodes[args[0]].kind != .Str_Lit {
			return 0, 0, false
		}
		return nodes[args[0]].a, nd.a, true
	}
	for s in stmts {
		nd := nodes[s]
		if nd.kind == .Assign && nd.c == 0 && nodes[nd.a].kind == .Name && ld_is_global_enum_call(nd.b) {
			has_any = true
			break
		}
		if _, ok := is_globals_members_update(s); ok {
			has_any = true
			break
		}
		if _, _, ok := is_convert_stmt(s); ok {
			has_convert = true
		} else if nd.kind == .If {
			for bs in list_get(nd.b) {
				if _, _, ok2 := is_convert_stmt(bs); ok2 {
					has_convert = true
				}
			}
		}
	}
	if !has_any && !has_convert {
		return
	}
	convert_seeded := false
	cbody_members := make(map[string][dynamic]u32, 4, context.temp_allocator)
	out := make([dynamic]u32, 0, len(stmts) + 32)
	emit_seed :: proc(out: ^[dynamic]u32, pos: u32, mod_name: string) {
		mk := node_add(Node{
			kind = .Call,
			pos = pos,
			a = node_add(Node{kind = .Name, pos = pos, a = intern("__canopy_mkmod")}),
			b = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = pos, a = intern(mod_name)})}),
		})
		mdict := node_add(Node{kind = .Attribute, pos = pos, a = mk, b = intern("__dict__")})
		upd := node_add(Node{kind = .Attribute, pos = pos, a = mdict, b = intern("update")})
		globs := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("globals")}), b = list_add([]u32{})})
		call := node_add(Node{kind = .Call, pos = pos, a = upd, b = list_add([]u32{globs})})
		append(out, node_add(Node{kind = .Expr_Stmt, pos = pos, a = call}))
	}
	for s in stmts {
		nd := nodes[s]
		if has_convert {
			if name_id, call_nd, ok := is_convert_stmt(s); ok {
				if !convert_seeded {
					emit_seed(&out, nd.pos, mod_name)
					convert_seeded = true
				}
				append(&out, node_add(Node{kind = .Assign, pos = nd.pos, a = node_add(Node{kind = .Name, pos = nd.pos, a = name_id}), b = call_nd}))
				continue
			}
			if nd.kind == .If {
				body := list_get(nd.b)
				if_has := false
				for bs in body {
					if _, _, ok := is_convert_stmt(bs); ok {
						if_has = true
						break
					}
				}
				if if_has {
					if !convert_seeded {
						emit_seed(&out, nd.pos, mod_name)
						convert_seeded = true
					}
					new_body := make([dynamic]u32, 0, len(body))
					for bs in body {
						if name_id, call_nd, ok := is_convert_stmt(bs); ok {
							append(&new_body, node_add(Node{kind = .Assign, pos = nodes[bs].pos, a = node_add(Node{kind = .Name, pos = nodes[bs].pos, a = name_id}), b = call_nd}))
						} else {
							append(&new_body, bs)
						}
					}
					nodes[s].b = list_add(new_body[:])
				}
			}
		}
		if nd.kind == .Func_Def {
			fn_name := intern_get(nd.a)
			if strings.has_prefix(fn_name, "__canopy_cbody") {
				if us := strings.index_byte(fn_name[len("__canopy_cbody"):], '_'); us >= 0 {
					cls_name := fn_name[len("__canopy_cbody") + us + 1:]
					members := make([dynamic]u32, 0, 16, context.temp_allocator)
					seen := make(map[u32]bool, 16, context.temp_allocator)
					for bs in list_get(nd.c) {
						bnd := nodes[bs]
						if bnd.kind == .Assign {
							ld_collect_ns_target(bnd.a, &members, &seen)
							for extra in list_get(bnd.c) {
								ld_collect_ns_target(extra, &members, &seen)
							}
						}
					}
					cbody_members[cls_name] = members
				}
			}
		}
		if nd.kind == .Assign && nd.c == 0 && nodes[nd.a].kind == .Name && ld_is_global_enum_call(nd.b) {
			cls_id := nodes[nd.a].a
			cls_name := intern_get(cls_id)
			mk := node_add(Node{
				kind = .Call,
				pos = nd.pos,
				a = node_add(Node{kind = .Name, pos = nd.pos, a = intern("__canopy_mkmod")}),
				b = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = nd.pos, a = intern(mod_name)})}),
			})
			append(&out, node_add(Node{kind = .Expr_Stmt, pos = nd.pos, a = mk}))
			append(&out, s)
			if members, ok := cbody_members[cls_name]; ok {
				for m in members {
					attr := node_add(Node{kind = .Attribute, pos = nd.pos, a = node_add(Node{kind = .Name, pos = nd.pos, a = cls_id}), b = m})
					append(&out, node_add(Node{kind = .Assign, pos = nd.pos, a = node_add(Node{kind = .Name, pos = nd.pos, a = m}), b = attr}))
				}
			}
			continue
		}
		if nd.kind == .Assign && nd.c == 0 && nodes[nd.a].kind == .Name {
			if members, ok := collect_enum_call_members(nd.b); ok {
				cbody_members[intern_get(nodes[nd.a].a)] = members
			}
		}
		if cls_id, ok := is_globals_members_update(s); ok {
			append(&out, s)
			if members, ok2 := cbody_members[intern_get(cls_id)]; ok2 {
				for m in members {
					attr := node_add(Node{kind = .Attribute, pos = nd.pos, a = node_add(Node{kind = .Name, pos = nd.pos, a = cls_id}), b = m})
					append(&out, node_add(Node{kind = .Assign, pos = nd.pos, a = node_add(Node{kind = .Name, pos = nd.pos, a = m}), b = attr}))
				}
			}
			continue
		}
		append(&out, s)
	}
	nodes[root].a = list_add(out[:])
}
ld_load :: proc(name_id: u32, f: Ld_Found, parent: int, pos: u32) -> int {
	if idx, known := ld_by_name[name_id]; known {
		return idx
	}
	idx := ld_register(name_id, f, parent, pos)
	ld_scan_module(idx)
	return idx
}

// Speculatively load a module imported inside a `try/except ImportError` (or Lib/third-party deferred import).
// If its top-level import tree hits a missing host external C library — or, when `allow_c` is true, an
// unguarded C module or C extension (.so/.pyd) — roll back the speculative modules and return -1 so the
// caller raises ModuleNotFoundError and takes its `except` branch.
ld_load_guarded :: proc(name_id: u32, f: Ld_Found, parent: int, pos: u32, allow_c: bool) -> (idx: int, missing_ext: int) {
	if existing, known := ld_by_name[name_id]; known {
		return existing, -1
	}
	if allow_c && ld_guarded_depth == 0 {
		if cached, failed := ld_guarded_failed[name_id]; failed {
			return -1, cached if cached >= 0 else -1
		}
	}
	saved_mods := len(ld_modules)
	saved_funcs := len(ld_funcs)
	saved_all_reachable := ld_all_reachable
	saved_def_globals := len(ld_deferred_globals)
	saved_def_lazy := len(ld_deferred_lazy)
	saved_user_refl := ld_user_computed_refl
	saved_lib_refl := ld_lib_computed_refl
	saved_user_eval := ld_user_eval_exec
	saved_subcl_refl := ld_has_subclasses_refl
	saved_unsafe_eval := ld_has_unsafe_eval_exec
	saved_dyn_import := ld_has_dyn_import
	saved_pkg_refl_n := len(ld_pkg_computed_refl)
	saved_chains := len(ld_attr_chains)
	saved_esc_names := len(ld_escaped_mod_names)
	saved_refl_exprs := len(ld_mod_refl_exprs)
	saved_refl_chains := len(ld_mod_refl_chains)
	saved_refl_names := len(ld_mod_refl_names)
	saved_ext_notes := len(ext_missing_notes)
	prev_allow_c := ld_guarded_allow_c
	prev_missing_ext := ld_guarded_missing_ext
	ld_guarded_depth += 1
	ld_guarded_allow_c = allow_c
	ld_guarded_missing_ext = -1
	ld_guarded_abort = false
	idx = ld_load(name_id, f, parent, pos)
	ld_guarded_depth -= 1
	missing_ext = ld_guarded_missing_ext
	ld_guarded_allow_c = prev_allow_c
	ld_guarded_missing_ext = prev_missing_ext
	if ld_guarded_abort {
		ld_guarded_abort = false
		for i in saved_mods ..< len(ld_modules) {
			delete_key(&ld_by_name, ld_modules[i].name)
		}
		resize(&ld_modules, saved_mods)
		for i in saved_funcs ..< len(ld_funcs) {
			delete_key(&ld_func_index, ld_funcs[i].node)
		}
		resize(&ld_funcs, saved_funcs)
		drop_sites := make([dynamic]u32, 0, 8, context.temp_allocator)
		for k, v in ld_sites {
			if v.mi >= saved_mods {
				append(&drop_sites, k)
			}
		}
		for k in drop_sites {
			delete_key(&ld_sites, k)
		}
		if len(drop_sites) > 0 {
			ld_sites_gen += 1
		}
		drop_gmods := make([dynamic]int, 0, 4, context.temp_allocator)
		for k in ld_globals_mods {
			if k >= saved_mods {
				append(&drop_gmods, k)
			}
		}
		for k in drop_gmods {
			delete_key(&ld_globals_mods, k)
		}
		drop_mrefs := make([dynamic]u64, 0, 16, context.temp_allocator)
		for k in ld_mod_refs {
			if int(k >> 32) >= saved_mods {
				append(&drop_mrefs, k)
			}
		}
		for k in drop_mrefs {
			delete_key(&ld_mod_refs, k)
		}
		drop_vnames := make([dynamic]u64, 0, 16, context.temp_allocator)
		for k in ld_val_names {
			if int(k >> 32) >= saved_mods {
				append(&drop_vnames, k)
			}
		}
		for k in drop_vnames {
			delete_key(&ld_val_names, k)
		}
		drop_narefs := make([dynamic]Ld_Attr_Key, 0, 16, context.temp_allocator)
		for k in ld_name_attr_refs {
			if k.mi >= saved_mods {
				append(&drop_narefs, k)
			}
		}
		for k in drop_narefs {
			delete_key(&ld_name_attr_refs, k)
		}
		drop_navals := make([dynamic]Ld_Attr_Key, 0, 16, context.temp_allocator)
		for k in ld_name_attr_vals {
			if k.mi >= saved_mods {
				append(&drop_navals, k)
			}
		}
		for k in drop_navals {
			delete_key(&ld_name_attr_vals, k)
		}
		drop_emods := make([dynamic]int, 0, 4, context.temp_allocator)
		for k in ld_direct_escaped_mods {
			if k >= saved_mods {
				append(&drop_emods, k)
			}
		}
		for k in drop_emods {
			delete_key(&ld_direct_escaped_mods, k)
		}
		drop_rtm := make([dynamic]u64, 0, 16, context.temp_allocator)
		for k in ld_rt_meth_name {
			if int(k >> 32) >= saved_mods {
				append(&drop_rtm, k)
			}
		}
		for k in drop_rtm {
			delete_key(&ld_rt_meth_name, k)
		}
		drop_rtmc := make([dynamic]u64, 0, 16, context.temp_allocator)
		for k in ld_rt_meth_cls {
			if int(k >> 32) >= saved_mods {
				append(&drop_rtmc, k)
			}
		}
		for k in drop_rtmc {
			delete_key(&ld_rt_meth_cls, k)
		}
		drop_cdef := make([dynamic]u64, 0, 16, context.temp_allocator)
		for k in ld_cls_deferrable {
			if int(k >> 32) >= saved_mods {
				append(&drop_cdef, k)
			}
		}
		for k in drop_cdef {
			delete_key(&ld_cls_deferrable, k)
			delete_key(&ld_cls_def_pos, k)
			delete_key(&ld_cls_has_init_subclass, k)
		}
		drop_mga := make([dynamic]u64, 0, 4, context.temp_allocator)
		for k in ld_mod_getattr_fn {
			if int(k >> 32) >= saved_mods {
				append(&drop_mga, k)
			}
		}
		for k in drop_mga {
			delete_key(&ld_mod_getattr_fn, k)
		}
		resize(&ld_deferred_globals, saved_def_globals)
		resize(&ld_deferred_lazy, saved_def_lazy)
		drop_dg := make([dynamic]u64, 0, 8, context.temp_allocator)
		for k in ld_deferred_global_set {
			if int(k >> 32) >= saved_mods {
				append(&drop_dg, k)
			}
		}
		for k in drop_dg {
			delete_key(&ld_deferred_global_set, k)
			delete_key(&ld_pure_dict_globals, k)
		}
		drop_mcr := make([dynamic]int, 0, 4, context.temp_allocator)
		for k in ld_mod_computed_refl {
			if k >= saved_mods {
				append(&drop_mcr, k)
			}
		}
		for k in drop_mcr {
			delete_key(&ld_mod_computed_refl, k)
		}
		drop_maa := make([dynamic]int, 0, 4, context.temp_allocator)
		for k in ld_mod_all_attrs {
			if k >= saved_mods {
				append(&drop_maa, k)
			}
		}
		for k in drop_maa {
			delete_key(&ld_mod_all_attrs, k)
		}
		if len(ld_pkg_computed_refl) > saved_pkg_refl_n {
			// Recompute remaining packages from surviving modules.
			keep_pkgs := make(map[string]bool, saved_pkg_refl_n, context.temp_allocator)
			for mi := 0; mi < saved_mods; mi += 1 {
				keep_pkgs[ld_top_pkg(ld_modules[mi].name_text)] = true
			}
			drop_pkg := make([dynamic]string, 0, 4, context.temp_allocator)
			for pk in ld_pkg_computed_refl {
				if !keep_pkgs[pk] {
					append(&drop_pkg, pk)
				}
			}
			for pk in drop_pkg {
				delete_key(&ld_pkg_computed_refl, pk)
			}
		}
		resize(&ld_attr_chains, saved_chains)
		resize(&ld_escaped_mod_names, saved_esc_names)
		resize(&ld_mod_refl_exprs, saved_refl_exprs)
		resize(&ld_mod_refl_chains, saved_refl_chains)
		resize(&ld_mod_refl_names, saved_refl_names)
		ld_importers_full_rebuild = true
		ld_sites_gen += 1
		ld_all_reachable = saved_all_reachable
		ld_user_computed_refl = saved_user_refl
		ld_lib_computed_refl = saved_lib_refl
		ld_user_eval_exec = saved_user_eval
		ld_has_subclasses_refl = saved_subcl_refl
		ld_has_unsafe_eval_exec = saved_unsafe_eval
		ld_has_dyn_import = saved_dyn_import
		resize(&ext_missing_notes, saved_ext_notes)
		if allow_c && ld_guarded_depth == 0 {
			ld_guarded_failed[name_id] = missing_ext if missing_ext >= 0 else -2
		}
		return -1, missing_ext
	}
	return idx, -1
}

ld_target_binds_name :: proc(t: u32, nm: u32) -> bool {
	if t == 0 {
		return false
	}
	tn := nodes[t]
	#partial switch tn.kind {
	case .Name:
		return tn.a == nm
	case .Tuple_Display, .List_Display:
		for item in list_get(tn.a) {
			if ld_target_binds_name(item, nm) {
				return true
			}
		}
	case .Starred:
		return ld_target_binds_name(tn.a, nm)
	}
	return false
}

ld_stmts_bind_local :: proc(ref: u32, nm: u32) -> (bound: bool, is_global: bool) {
	for s in list_get(ref) {
		sn := nodes[s]
		#partial switch sn.kind {
		case .Pass:
			if sn.a == 1 {
				for g in list_get(sn.b) {
					if g == nm {
						return false, true
					}
				}
			}
		case .Assign:
			if ld_target_binds_name(sn.a, nm) {
				bound = true
			}
			for t in list_get(sn.c) {
				if ld_target_binds_name(t, nm) {
					bound = true
				}
			}
		case .Ann_Assign:
			if ld_target_binds_name(sn.a, nm) {
				bound = true
			}
		case .For:
			if ld_target_binds_name(sn.a, nm) {
				bound = true
			}
			b, g := ld_stmts_bind_local(sn.c, nm)
			if g { return false, true }
			if b { bound = true }
		case .If:
			b1, g1 := ld_stmts_bind_local(sn.b, nm)
			if g1 { return false, true }
			b2, g2 := ld_stmts_bind_local(sn.c, nm)
			if g2 { return false, true }
			if b1 || b2 { bound = true }
		case .While:
			b, g := ld_stmts_bind_local(sn.b, nm)
			if g { return false, true }
			if b { bound = true }
		case .Try:
			b1, g1 := ld_stmts_bind_local(sn.a, nm)
			if g1 { return false, true }
			if b1 { bound = true }
			for h in list_get(sn.b) {
				hn := nodes[h]
				if hn.b == nm { bound = true }
				bh, gh := ld_stmts_bind_local(hn.c, nm)
				if gh { return false, true }
				if bh { bound = true }
			}
			b2, g2 := ld_stmts_bind_local(sn.c, nm)
			if g2 { return false, true }
			b3, g3 := ld_stmts_bind_local(sn.d, nm)
			if g3 { return false, true }
			if b2 || b3 { bound = true }
		}
	}
	return bound, false
}

ld_func_binds_globals :: proc(fn_node: u32) -> bool {
	nd := nodes[fn_node]
	g_id := intern("globals")
	params := list_get(nd.b)
	for k := 0; k + 2 < len(params); k += 3 {
		if params[k] == g_id {
			return true
		}
	}
	bound, is_global := ld_stmts_bind_local(nd.c, g_id)
	return bound && !is_global
}

ld_stmt_terminates :: proc(mi: int, s: u32) -> bool {
	if s == 0 {
		return false
	}
	nd := nodes[s]
	#partial switch nd.kind {
	case .Raise, .Return, .Break, .Continue:
		return true
	case .If:
		switch ld_main_guard(mi, nd.a) {
		case 1:
			return ld_stmts_terminate(mi, nd.c)
		case 2:
			return ld_stmts_terminate(mi, nd.b)
		case:
			return ld_stmts_terminate(mi, nd.b) && ld_stmts_terminate(mi, nd.c)
		}
	}
	return false
}

ld_stmts_terminate :: proc(mi: int, ref: u32) -> bool {
	for s in list_get(ref) {
		if ld_stmt_terminates(mi, s) {
			return true
		}
	}
	return false
}

ld_scan_module :: proc(mi: int) {
	saved_source, saved_path, saved_cur := ld_enter(mi)
	ctx := Ld_Ctx{mi = mi}
	for stmt, i in list_get(nodes[ld_modules[mi].root].a) {
		ctx.top = i
		ld_scan_stmt(ctx, stmt)
		if ld_guarded_abort || ld_stmt_terminates(mi, stmt) {
			break
		}
	}
	ld_leave(saved_source, saved_path, saved_cur)
}

ld_expr_str_prefix :: proc(n: u32) -> string {
	cur := n
	for cur != 0 {
		nd := nodes[cur]
		if nd.kind == .Str_Lit {
			return intern_get(nd.a)
		}
		if nd.kind == .Binary && nd.op == .Add {
			cur = nd.a
			continue
		}
		break
	}
	return ""
}

ld_is_implicit_protocol_method :: proc(id: u32) -> bool {
	switch intern_get(id) {
	case "write", "flush", "keys", "send", "throw", "close", "insert",
	     "read", "read1", "readable", "readall", "readinto", "readline",
	     "writable", "seek", "seekable", "tell", "truncate",
	     "closed", "fileno", "isatty", "decode", "reset", "getstate", "setstate":
		return true
	}
	return false
}

ld_matches_attr_prefix :: proc(id: u32) -> bool {
	if len(ld_attr_prefixes) == 0 {
		return false
	}
	name := intern_get(id)
	for pfx in ld_attr_prefixes {
		if strings.has_prefix(name, pfx) {
			return true
		}
	}
	return false
}

ld_is_known_safe_class_deco_expr :: proc(e: u32, stmts: []u32) -> bool {
	if e == 0 {
		return false
	}
	nd := nodes[e]
	// Resolve hoisted decorator factory temp: `__canopy_dcN = dec(...)`
	if nd.kind == .Name && strings.has_prefix(intern_get(nd.a), "__canopy_dc") {
		for s in stmts {
			sn := nodes[s]
			if sn.kind == .Assign && sn.c == 0 && nodes[sn.a].kind == .Name && nodes[sn.a].a == nd.a {
				if nodes[sn.b].kind == .Call {
					return ld_is_known_safe_class_deco_expr(nodes[sn.b].a, stmts)
				}
				return ld_is_known_safe_class_deco_expr(sn.b, stmts)
			}
		}
		return false
	}
	if nd.kind == .Name {
		switch intern_get(nd.a) {
		case "dataclass", "total_ordering", "final", "runtime_checkable":
			return true
		}
		return false
	}
	if nd.kind == .Attribute {
		switch intern_get(nd.b) {
		case "dataclass", "total_ordering", "final", "runtime_checkable":
			return true
		case "auto":
			// `rich.repr.auto` or `repr.auto`
			if nodes[nd.a].kind == .Attribute && intern_get(nodes[nd.a].b) == "repr" {
				return true
			}
			if nodes[nd.a].kind == .Name && intern_get(nodes[nd.a].a) == "repr" {
				return true
			}
		}
	}
	return false
}

ld_all_class_decos_safe :: proc(rhs: u32, stmts: []u32, prep_var: u32, cls_var: u32) -> bool {
	cur := rhs
	for cur != 0 {
		nd := nodes[cur]
		if cls_var != 0 && nd.kind == .Name && nd.a == cls_var {
			return true
		}
		// Plain `prep[0]("K", prep[2], prep[1])` call
		if nd.kind == .Call && nodes[nd.a].kind == .Subscript &&
		   nodes[nodes[nd.a].a].kind == .Name && nodes[nodes[nd.a].a].a == prep_var {
			return true
		}
		// Decorator wrap: `dec(inner)`
		if nd.kind == .Call && nd.c == 0 {
			args := list_get(nd.b)
			if len(args) == 1 && ld_is_known_safe_class_deco_expr(nd.a, stmts) {
				cur = args[0]
				continue
			}
		}
		return false
	}
	return false
}

// Pure Python builtin base classes that have no user `__init_subclass__` side effects at class creation time.
ld_is_pure_base_name :: proc(mi: int, id: u32) -> bool {
	if id != 0 && ld_in_lib(ld_modules[mi].path) && intern_get(id) == "GenericAlias" {
		return true
	}
	if id != 0 && ld_cls_deferrable[ld_ref_key(mi, id)] && !ld_cls_has_init_subclass[ld_ref_key(mi, id)] {
		return true
	}
	if id == 0 || ld_modules[mi].defined[id] {
		return false
	}
	switch intern_get(id) {
	case "object", "BaseException", "Exception", "ArithmeticError", "BufferError", "LookupError",
	     "AssertionError", "AttributeError", "EOFError", "FloatingPointError", "GeneratorExit",
	     "ImportError", "ModuleNotFoundError", "IndexError", "KeyError", "KeyboardInterrupt",
	     "MemoryError", "NameError", "NotImplementedError", "OSError", "IOError", "OverflowError",
	     "RecursionError", "ReferenceError", "RuntimeError", "StopIteration", "StopAsyncIteration",
	     "SyntaxError", "IndentationError", "TabError", "SystemError", "SystemExit", "TypeError",
	     "UnboundLocalError", "UnicodeError", "UnicodeDecodeError", "UnicodeEncodeError",
	     "UnicodeTranslateError", "ValueError", "ZeroDivisionError", "Warning", "UserWarning",
	     "DeprecationWarning", "PendingDeprecationWarning", "SyntaxWarning", "RuntimeWarning",
	     "FutureWarning", "ImportWarning", "UnicodeWarning", "BytesWarning", "EncodingWarning",
	     "ResourceWarning", "dict", "list", "tuple", "set", "frozenset", "int", "float", "str",
	     "bytes", "bytearray":
		return true
	}
	return false
}

// Returns true if `expr` is a side-effect-free base class expression: either a pure builtin /
// same-module deferrable class without `__init_subclass__`, or an imported deferrable class
// (`from mod import Base` or `mod.Base`) without `__init_subclass__`.
ld_is_pure_base_expr :: proc(mi: int, expr: u32) -> bool {
	if expr == 0 {
		return false
	}
	nd := nodes[expr]
	if nd.kind == .Name {
		if ld_is_pure_base_name(mi, nd.a) {
			return true
		}
		if nd.a == 0 {
			return false
		}
		for st in ld_modules[mi].sites {
			if site, known := ld_sites[st]; known {
				for b in site.binds {
					if b.kind == .Attr && b.name == nd.a && b.target >= 0 && b.target < len(ld_modules) {
						tk := ld_ref_key(b.target, b.attr)
						if ld_cls_deferrable[tk] && !ld_cls_has_init_subclass[tk] && ld_name_single_assign_in_mod(mi, nd.a, st) {
							return true
						}
					}
				}
			}
		}
		return false
	}
	if nd.kind == .Attribute && nodes[nd.a].kind == .Name {
		base_name := nodes[nd.a].a
		if base_name == 0 {
			return false
		}
		for st in ld_modules[mi].sites {
			if site, known := ld_sites[st]; known {
				for b in site.binds {
					if b.kind == .Alias && b.name == base_name && b.target >= 0 && b.target < len(ld_modules) {
						tk := ld_ref_key(b.target, nd.b)
						if ld_cls_deferrable[tk] && !ld_cls_has_init_subclass[tk] && ld_name_single_assign_in_mod(mi, base_name, st) {
							return true
						}
					}
				}
			}
		}
	}
	return false
}

// Returns true if `nm` is only bound by `assign_stmt` across the entire module `mi` (never rebound or deleted).
ld_name_single_assign_in_mod :: proc(mi: int, nm: u32, assign_stmt: u32) -> bool {
	check_stmts :: proc(stmts: []u32, nm: u32, assign_stmt: u32) -> bool {
		for s in stmts {
			if s == assign_stmt {
				continue
			}
			sn := nodes[s]
			#partial switch sn.kind {
			case .Assign:
				if ld_single_target_binds(sn.a, nm) { return false }
				for t in list_get(sn.c) {
					if ld_single_target_binds(t, nm) { return false }
				}
			case .Ann_Assign, .Aug_Assign:
				if ld_single_target_binds(sn.a, nm) { return false }
			case .Del:
				for t in list_get(sn.a) {
					if nodes[t].kind == .Name && nodes[t].a == nm { return false }
				}
			case .Func_Def, .Class_Def:
				if sn.a == nm { return false }
			case .Import:
				words := list_get(sn.a)
				for i := 0; i + 1 < len(words); i += 2 {
					bound := words[i + 1] if words[i + 1] != 0 else words[i]
					if bound == nm { return false }
				}
			case .Import_From:
				if sn.d != 0 { return false }
				words := list_get(sn.c)
				for i := 0; i + 1 < len(words); i += 2 {
					bound := words[i + 1] if words[i + 1] != 0 else words[i]
					if bound == nm { return false }
				}
			case .If:
				if !check_stmts(list_get(sn.b), nm, assign_stmt) || !check_stmts(list_get(sn.c), nm, assign_stmt) { return false }
			case .While:
				if !check_stmts(list_get(sn.b), nm, assign_stmt) { return false }
			case .For:
				if ld_single_target_binds(sn.a, nm) || !check_stmts(list_get(sn.c), nm, assign_stmt) || !check_stmts(list_get(sn.d), nm, assign_stmt) { return false }
			case .Try:
				if !check_stmts(list_get(sn.a), nm, assign_stmt) || !check_stmts(list_get(sn.c), nm, assign_stmt) || !check_stmts(list_get(sn.d), nm, assign_stmt) { return false }
				for h in list_get(sn.b) {
					if nodes[h].b == nm || !check_stmts(list_get(nodes[h].c), nm, assign_stmt) { return false }
				}
			}
		}
		return true
	}
	return check_stmts(list_get(nodes[ld_modules[mi].root].a), nm, assign_stmt)
}

ld_single_target_binds :: proc(t: u32, nm: u32) -> bool {
	if t == 0 { return false }
	tn := nodes[t]
	#partial switch tn.kind {
	case .Name:
		return tn.a == nm
	case .Starred:
		return ld_single_target_binds(tn.a, nm)
	case .Tuple_Display, .List_Display:
		for it in list_get(tn.a) {
			if ld_single_target_binds(it, nm) { return true }
		}
	}
	return false
}

// Returns true if `fn_name` is a single undecorated top-level `def` in module `mi` that only
// validates `callable(val_param)` and stores `dict_name[key_param] = val_param` into a pure
// module-level dict `dict_name` (e.g. `copyreg.pickle`), without invoking `val_param`.
ld_is_pure_table_registrar :: proc(mi: int, fn_name: u32) -> (dict_name: u32, val_arg_idx: int, ok: bool) {
	fn_node: u32 = 0
	fn_count := 0
	for s in list_get(nodes[ld_modules[mi].root].a) {
		sn := nodes[s]
		if sn.kind == .Func_Def && sn.a == fn_name {
			fn_node = s
			fn_count += 1
		} else if sn.kind == .Assign && nodes[sn.a].kind == .Name && nodes[sn.a].a == fn_name {
			return 0, -1, false
		}
	}
	if fn_count != 1 || fn_node == 0 || .Decorated in nodes[fn_node].flags {
		return 0, -1, false
	}
	params := list_get(nodes[fn_node].b)
	n_params := len(params) / 3
	if n_params < 2 {
		return 0, -1, false
	}
	for pi in 0 ..< n_params {
		pn := params[pi * 3]
		if pn == 0 || strings.has_prefix(intern_get(pn), "*") {
			return 0, -1, false
		}
	}
	found_dict: u32 = 0
	found_val_idx := -1
	for s in list_get(nodes[fn_node].c) {
		sn := nodes[s]
		#partial switch sn.kind {
		case .Pass:
			continue
		case .Expr_Stmt:
			if nodes[sn.a].kind == .Str_Lit { continue }
			return 0, -1, false
		case .Assign:
			if sn.c == 0 && nodes[sn.a].kind == .Subscript && nodes[nodes[sn.a].a].kind == .Name &&
			   nodes[sn.b].kind == .Name && ld_pure_dict_globals[ld_ref_key(mi, nodes[nodes[sn.a].a].a)] {
				dict_id := nodes[nodes[sn.a].a].a
				vnm := nodes[sn.b].a
				vidx := -1
				for pi in 0 ..< n_params {
					if params[pi * 3] == vnm {
						vidx = pi
						break
					}
				}
				if vidx < 0 || pr_count_name_expr(nodes[sn.a].b, vnm) > 0 {
					return 0, -1, false
				}
				if found_dict != 0 && (found_dict != dict_id || found_val_idx != vidx) {
					return 0, -1, false
				}
				found_dict = dict_id
				found_val_idx = vidx
				continue
			}
			return 0, -1, false
		case .If:
			// Allow `if not callable(p): raise ...` or `if other_p is not None: ...` that doesn't touch val_param.
			cond := nodes[sn.a]
			if cond.kind == .Unary && cond.op == .Not && nodes[cond.a].kind == .Call &&
			   nodes[nodes[cond.a].a].kind == .Name && intern_get(nodes[nodes[cond.a].a].a) == "callable" &&
			   !ld_modules[mi].defined[nodes[nodes[cond.a].a].a] && len(list_get(nodes[cond.a].b)) == 1 &&
			   nodes[list_get(nodes[cond.a].b)[0]].kind == .Name && sn.c == 0 {
				body := list_get(sn.b)
				if len(body) == 1 && nodes[body[0]].kind == .Raise {
					continue
				}
			}
			if found_val_idx >= 0 {
				vnm := params[found_val_idx * 3]
				if pr_count_name_expr(sn.a, vnm) == 0 &&
				   pr_count_name_stmts(list_get(sn.b), vnm, -1) == 0 &&
				   pr_count_name_stmts(list_get(sn.c), vnm, -1) == 0 &&
				   pr_count_name_expr(sn.a, found_dict) == 0 &&
				   pr_count_name_stmts(list_get(sn.b), found_dict, -1) == 0 &&
				   pr_count_name_stmts(list_get(sn.c), found_dict, -1) == 0 {
					continue
				}
			}
			return 0, -1, false
		case:
			return 0, -1, false
		}
	}
	if found_dict == 0 || found_val_idx < 0 {
		return 0, -1, false
	}
	return found_dict, found_val_idx, true
}

ld_cbody_defines_init_subclass :: proc(fn_node: u32) -> bool {
	init_sub_id := intern("__init_subclass__")
	for s in list_get(nodes[fn_node].c) {
		sn := nodes[s]
		if sn.kind == .Assign && nodes[sn.a].kind == .Subscript &&
		   nodes[nodes[sn.a].b].kind == .Str_Lit && nodes[nodes[sn.a].b].a == init_sub_id {
			return true
		}
	}
	return false
}

ld_classdef_defines_init_subclass :: proc(body_ref: u32) -> bool {
	init_sub_id := intern("__init_subclass__")
	for s in list_get(body_ref) {
		sn := nodes[s]
		if sn.kind == .Func_Def && sn.a == init_sub_id {
			return true
		}
		if sn.kind == .Assign && nodes[sn.a].kind == .Name && nodes[sn.a].a == init_sub_id {
			return true
		}
	}
	return false
}

// Serialization/copy protocol dunders are only invoked by pickle/copy or explicit attribute lookup
// (never implicitly by VM bytecode), so they only become reachable when their name is in `ld_attr_refs`.
ld_is_implicit_dunder :: proc(id: u32) -> bool {
	if !ck_is_dunder(id) {
		return false
	}
	switch intern_get(id) {
	case "__reduce__", "__reduce_ex__", "__getstate__", "__setstate__",
	     "__getnewargs__", "__getnewargs_ex__", "__copy__", "__deepcopy__":
		return false
	}
	return true
}

// Known CPython stdlib / site-packages template code generators whose eval/exec builds
// boilerplate in a fresh dict without importing arbitrary modules.
ld_is_safe_lib_eval_path :: proc(path: string) -> bool {
	if ld_in_lib(path) {
		return strings.has_suffix(path, "collections/__init__.py") ||
			strings.has_suffix(path, "collections\\__init__.py") ||
			strings.has_suffix(path, "dataclasses.py") ||
			strings.has_suffix(path, "hashlib.py") ||
			strings.has_suffix(path, "inspect.py")
	}
	if strings.contains(path, "site-packages") {
		return strings.has_suffix(path, "attr/_make.py") || strings.has_suffix(path, "attr\\_make.py")
	}
	return false
}

// True when module-level `var_name = globals()` is strictly write-only: every use of `var_name`
// across the module is either that assignment, a subscript store `var_name[...] = ...`, or `del var_name`.
// Such an alias never reads or invokes functions/classes from the module namespace (e.g. Lib/inspect.py:170).
ld_is_writeonly_globals_alias :: proc(mi: int, var_name: u32, assign_stmt: u32) -> bool {
	root_stmts := list_get(nodes[ld_modules[mi].root].a)
	check_block :: proc(stmts: []u32, var_name: u32, assign_stmt: u32, top_level: bool) -> bool {
		for s in stmts {
			if s == assign_stmt {
				continue
			}
			nd := nodes[s]
			#partial switch nd.kind {
			case .Assign:
				if top_level && nd.c == 0 && nodes[nd.a].kind == .Subscript &&
				   nodes[nodes[nd.a].a].kind == .Name && nodes[nodes[nd.a].a].a == var_name {
					if pr_count_name_expr(nodes[nd.a].b, var_name) > 0 || pr_count_name_expr(nd.b, var_name) > 0 {
						return false
					}
					continue
				}
				if pr_count_name_stmts([]u32{s}, var_name, -1) > 0 {
					return false
				}
			case .Del:
				if top_level {
					ok_del := true
					for t in list_get(nd.a) {
						if nodes[t].kind == .Name && nodes[t].a == var_name {
							continue
						}
						if pr_count_name_expr(t, var_name) > 0 {
							ok_del = false
							break
						}
					}
					if ok_del {
						continue
					}
				}
				return false
			case .For:
				if pr_count_name_expr(nd.a, var_name) > 0 || pr_count_name_expr(nd.b, var_name) > 0 {
					return false
				}
				if !check_block(list_get(nd.c), var_name, assign_stmt, top_level) {
					return false
				}
			case .If:
				if pr_count_name_expr(nd.a, var_name) > 0 {
					return false
				}
				if !check_block(list_get(nd.b), var_name, assign_stmt, top_level) ||
				   !check_block(list_get(nd.c), var_name, assign_stmt, top_level) {
					return false
				}
			case .While:
				if pr_count_name_expr(nd.a, var_name) > 0 {
					return false
				}
				if !check_block(list_get(nd.b), var_name, assign_stmt, top_level) {
					return false
				}
			case .Try:
				if !check_block(list_get(nd.a), var_name, assign_stmt, top_level) ||
				   !check_block(list_get(nd.c), var_name, assign_stmt, top_level) ||
				   !check_block(list_get(nd.d), var_name, assign_stmt, top_level) {
					return false
				}
				for h in list_get(nd.b) {
					if pr_count_name_expr(nodes[h].a, var_name) > 0 ||
					   !check_block(list_get(nodes[h].c), var_name, assign_stmt, top_level) {
						return false
					}
				}
			case:
				if pr_count_name_stmts([]u32{s}, var_name, -1) > 0 {
					return false
				}
			}
		}
		return true
	}
	return check_block(root_stmts, var_name, assign_stmt, true)
}

ld_find_cbody_prep_meta :: proc(stmts: []u32, cbody_name: u32) -> (found: bool, meta_node: u32, decos_safe: bool, cls_name: u32, bases_node: u32) {
	for i := 0; i < len(stmts); i += 1 {
		s := stmts[i]
		nd := nodes[s]
		#partial switch nd.kind {
		case .If:
			if f, m, ds, cn, bn := ld_find_cbody_prep_meta(list_get(nd.b), cbody_name); f {
				return true, m, ds, cn, bn
			}
			if f, m, ds, cn, bn := ld_find_cbody_prep_meta(list_get(nd.c), cbody_name); f {
				return true, m, ds, cn, bn
			}
		case .Try:
			if f, m, ds, cn, bn := ld_find_cbody_prep_meta(list_get(nd.a), cbody_name); f {
				return true, m, ds, cn, bn
			}
			for h in list_get(nd.b) {
				if f, m, ds, cn, bn := ld_find_cbody_prep_meta(list_get(nodes[h].c), cbody_name); f {
					return true, m, ds, cn, bn
				}
			}
			if f, m, ds, cn, bn := ld_find_cbody_prep_meta(list_get(nd.c), cbody_name); f {
				return true, m, ds, cn, bn
			}
			if f, m, ds, cn, bn := ld_find_cbody_prep_meta(list_get(nd.d), cbody_name); f {
				return true, m, ds, cn, bn
			}
		case .Expr_Stmt:
			call := nodes[nd.a]
			if call.kind == .Call && nodes[call.a].kind == .Name && nodes[call.a].a == cbody_name && i > 0 {
				prev := nodes[stmts[i - 1]]
				if prev.kind == .Assign && nodes[prev.b].kind == .Call &&
				   nodes[nodes[prev.b].a].kind == .Name && intern_get(nodes[nodes[prev.b].a].a) == "__canopy_prepare" {
					pargs := list_get(nodes[prev.b].b)
					if len(pargs) >= 1 && nodes[prev.a].kind == .Name {
						prep_var := nodes[prev.a].a
						safe := false
						cname: u32 = 0
						bnode: u32 = pargs[2] if len(pargs) >= 3 else 0
						if bnode != 0 && nodes[bnode].kind == .Name && i >= 2 {
							prev2 := nodes[stmts[i - 2]]
							if prev2.kind == .Assign && prev2.c == 0 && nodes[prev2.a].kind == .Name && nodes[prev2.a].a == nodes[bnode].a {
								bnode = prev2.b
							}
						}
						if i + 1 < len(stmts) {
							next1 := nodes[stmts[i + 1]]
							if next1.kind == .Assign && nodes[next1.a].kind == .Name {
								if strings.has_prefix(intern_get(nodes[next1.a].a), "__canopy_cls") && i + 2 < len(stmts) {
									next2 := nodes[stmts[i + 2]]
									if next2.kind == .Assign {
										safe = ld_all_class_decos_safe(next2.b, stmts, prep_var, nodes[next1.a].a)
										if nodes[next2.a].kind == .Name {
											cname = nodes[next2.a].a
										}
									}
								} else {
									safe = ld_all_class_decos_safe(next1.b, stmts, prep_var, 0)
									cname = nodes[next1.a].a
								}
							}
						}
						return true, pargs[0], safe, cname, bnode
					}
				}
			}
		}
	}
	return false, 0, false, 0, 0
}

ld_cbody_is_opaque :: proc(mi: int, fn_node: u32) -> bool {
	nd := nodes[fn_node]
	if ld_modules[mi].name_text == "codecs" {
		return true
	}
	found, meta, decos_safe, _, _ := ld_find_cbody_prep_meta(list_get(nodes[ld_modules[mi].root].a), nd.a)
	if !found || meta == 0 {
		return true
	}
	if .Decorated in nd.flags && !decos_safe {
		return true
	}
	mn := nodes[meta]
	if mn.kind != .Name {
		return true
	}
	mt := intern_get(mn.a)
	if mt == "__canopy_type" {
		return false
	}
	if ld_in_lib(ld_modules[mi].path) && (mt == "ABCMeta" || mt == "_DeprecateByteStringMeta") {
		return false
	}
	return true
}

// Returns true if `fn_name` is a single top-level 1-arg decorator in module `mi` that wraps its
// parameter without calling it at decoration time (e.g. `importlib._bootstrap_external._check_name`).
ld_is_local_safe_meth_wrapper :: proc(mi: int, fn_name: u32) -> bool {
	fn_node: u32 = 0
	fn_count := 0
	for s in list_get(nodes[ld_modules[mi].root].a) {
		sn := nodes[s]
		if sn.kind == .Func_Def && sn.a == fn_name {
			fn_node = s
			fn_count += 1
		} else if sn.kind == .Assign && nodes[sn.a].kind == .Name && nodes[sn.a].a == fn_name {
			return false
		}
	}
	if fn_count != 1 || fn_node == 0 || .Decorated in nodes[fn_node].flags {
		return false
	}
	params := list_get(nodes[fn_node].b)
	if len(params) != 3 {
		return false
	}
	param_nm := params[0]
	if param_nm == 0 || strings.has_prefix(intern_get(param_nm), "*") {
		return false
	}
	expr_safe :: proc(mi: int, e: u32, p: u32) -> bool {
		if e == 0 {
			return true
		}
		en := nodes[e]
		#partial switch en.kind {
		case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit, .Lambda:
			return true
		case .Name:
			return en.a != p
		case .Attribute:
			if nodes[en.a].kind == .Name && nodes[en.a].a == p {
				return true
			}
			return expr_safe(mi, en.a, p)
		case .Unary, .Starred:
			return expr_safe(mi, en.a, p)
		case .Binary, .Bool_Op, .Subscript:
			return expr_safe(mi, en.a, p) && expr_safe(mi, en.b, p)
		case .Compare:
			if !expr_safe(mi, en.a, p) { return false }
			words := list_get(en.b)
			for i := 1; i < len(words); i += 2 {
				if !expr_safe(mi, words[i], p) { return false }
			}
			return true
		case .If_Exp, .Slice:
			return expr_safe(mi, en.a, p) && expr_safe(mi, en.b, p) && expr_safe(mi, en.c, p)
		case .Tuple_Display, .List_Display, .Set_Display:
			for it in list_get(en.a) {
				if !expr_safe(mi, it, p) { return false }
			}
			return true
		case .Dict_Display:
			words := list_get(en.a)
			for i := 0; i + 1 < len(words); i += 2 {
				if !expr_safe(mi, words[i], p) || !expr_safe(mi, words[i + 1], p) { return false }
			}
			return true
		case .Call:
			// Never allow calling `p(...)` directly.
			if nodes[en.a].kind == .Name && nodes[en.a].a == p {
				return false
			}
			if !expr_safe(mi, en.a, p) {
				return false
			}
			cn := ""
			if nodes[en.a].kind == .Name {
				cn = intern_get(nodes[en.a].a)
			} else if nodes[en.a].kind == .Attribute {
				cn = intern_get(nodes[en.a].b)
			}
			// Capturing `p` into a wrapper closure env or copying metadata never invokes `p`.
			if cn == "__canopy_closure" || cn == "getattr" || cn == "hasattr" || cn == "setattr" ||
			   cn == "wraps" || cn == "update_wrapper" ||
			   (cn == "_wrap" && ld_in_lib(ld_modules[mi].path)) {
				return true
			}
			for a in list_get(en.b) {
				if !expr_safe(mi, a, p) { return false }
			}
			kw := list_get(en.c)
			for k := 0; k + 1 < len(kw); k += 2 {
				if !expr_safe(mi, kw[k + 1], p) { return false }
			}
			return true
		}
		return false
	}
	stmts_safe :: proc(mi: int, ref: u32, p: u32) -> bool {
		for s in list_get(ref) {
			sn := nodes[s]
			#partial switch sn.kind {
			case .Pass, .Break, .Continue, .Func_Def, .Class_Def:
				continue
			case .Expr_Stmt, .Return:
				if !expr_safe(mi, sn.a, p) { return false }
			case .Assign:
				if !expr_safe(mi, sn.a, p) || !expr_safe(mi, sn.b, p) { return false }
				for t in list_get(sn.c) {
					if !expr_safe(mi, t, p) { return false }
				}
			case .If:
				if !expr_safe(mi, sn.a, p) || !stmts_safe(mi, sn.b, p) || !stmts_safe(mi, sn.c, p) { return false }
			case .While:
				if !expr_safe(mi, sn.a, p) || !stmts_safe(mi, sn.b, p) { return false }
			case .For:
				if !expr_safe(mi, sn.b, p) || !stmts_safe(mi, sn.c, p) { return false }
			case .Try:
				if !stmts_safe(mi, sn.a, p) || !stmts_safe(mi, sn.c, p) || !stmts_safe(mi, sn.d, p) { return false }
				for h in list_get(sn.b) {
					if !stmts_safe(mi, nodes[h].c, p) { return false }
				}
			case:
				return false
			}
		}
		return true
	}
	return stmts_safe(mi, nodes[fn_node].c, param_nm)
}

// Returns true if `deco` is a known side-effect-free stdlib method wrapper decorator
// (`contextlib.contextmanager`/`asynccontextmanager`, `functools.lru_cache`/`cache`/`cached_property`)
// that wraps a function at class creation time without calling its body.
ld_is_safe_meth_wrapper :: proc(mi: int, deco: u32, body_stmts: []u32) -> bool {
	dn := nodes[deco]
	// Resolve hoisted decorator temp: `__canopy_dcN = dec` or `__canopy_dcN = dec(...)`.
	if dn.kind == .Name && strings.has_prefix(intern_get(dn.a), "__canopy_dc") {
		for bs in body_stmts {
			sn := nodes[bs]
			if sn.kind == .Assign && sn.c == 0 && nodes[sn.a].kind == .Name && nodes[sn.a].a == dn.a {
				dn = nodes[sn.b]
				break
			}
		}
	}
	// Handle decorator factory calls like `@lru_cache(maxsize=128)` -> inspect callee `dn.a`.
	is_factory := false
	if dn.kind == .Call {
		is_factory = true
		dn = nodes[dn.a]
	}
	if dn.kind == .Name {
		if !is_factory && ld_is_local_safe_meth_wrapper(mi, dn.a) {
			return true
		}
		if !is_factory && !ld_modules[mi].defined[dn.a] {
			bt := intern_get(dn.a)
			if bt == "classmethod" || bt == "staticmethod" || bt == "property" {
				return true
			}
		}
		for st in ld_modules[mi].sites {
			if site, known := ld_sites[st]; known {
				for b in site.binds {
					if b.kind == .Attr && b.name == dn.a && b.target >= 0 && b.target < len(ld_modules) && ld_name_single_assign_in_mod(mi, dn.a, st) {
						mt := ld_modules[b.target].name_text
						at := intern_get(b.attr)
						if mt == "contextlib" && (at == "asynccontextmanager" || at == "contextmanager") {
							return true
						}
						if mt == "functools" && (at == "lru_cache" || at == "cache" || at == "cached_property") {
							return true
						}
						if mt == "warnings" && at == "deprecated" {
							return true
						}
					}
				}
			}
		}
		return false
	}
	if dn.kind == .Attribute && nodes[dn.a].kind == .Name {
		base_name := nodes[dn.a].a
		at := intern_get(dn.b)
		for st in ld_modules[mi].sites {
			if site, known := ld_sites[st]; known {
				for b in site.binds {
					if b.kind == .Alias && b.name == base_name && b.target >= 0 && b.target < len(ld_modules) && ld_name_single_assign_in_mod(mi, base_name, st) {
						mt := ld_modules[b.target].name_text
						if mt == "contextlib" && (at == "asynccontextmanager" || at == "contextmanager") {
							return true
						}
						if mt == "functools" && (at == "lru_cache" || at == "cache" || at == "cached_property") {
							return true
						}
						if mt == "warnings" && at == "deprecated" {
							return true
						}
					}
				}
			}
		}
	}
	return false
}

// Eagerly records `ld_cls_deferrable` and `ld_cls_def_pos` when scanning a module-level
// `__canopy_cbodyN_Cls(__canopy_nsN, ...)` call, before subsequent aliases like `_Cls = Cls`
// are scanned in the same module.
ld_register_cbody_deferrable :: proc(mi: int, cbody_name: u32, pos: u32) {
	fn_node: u32 = 0
	for f in ld_funcs {
		if f.mi == mi && f.cls == 0 && f.name == cbody_name {
			fn_node = f.node
			break
		}
	}
	if fn_node == 0 || ld_cbody_is_opaque(mi, fn_node) {
		return
	}
	_, _, _, cls_name, bases_node := ld_find_cbody_prep_meta(list_get(nodes[ld_modules[mi].root].a), cbody_name)
	if cls_name == 0 || .Decorated in nodes[fn_node].flags {
		return
	}
	bases_pure := true
	if bases_node != 0 {
		bn := nodes[bases_node]
		if bn.kind != .Tuple_Display {
			bases_pure = false
		} else {
			for it in list_get(bn.a) {
				if !ld_is_pure_base_expr(mi, it) {
					bases_pure = false
					break
				}
			}
		}
	}
	if bases_pure {
		ck := ld_ref_key(mi, cls_name)
		ld_cls_deferrable[ck] = true
		ld_cls_def_pos[ck] = pos
		if ld_cbody_defines_init_subclass(fn_node) {
			ld_cls_has_init_subclass[ck] = true
		}
	}
}

// If `__canopy_basesN = (Base1, ...)` belongs to a deferrable runtime class `Cls` in module `mi`,
// eagerly mark `Cls` deferrable and defer scanning the base tuple until `Cls` becomes reachable.
ld_try_defer_rt_bases :: proc(mi: int, bases_var: u32, tuple_expr: u32, pos: u32) -> bool {
	if tuple_expr == 0 || nodes[tuple_expr].kind != .Tuple_Display {
		return false
	}
	find_cbody_for_bases :: proc(stmts: []u32, bases_var: u32) -> u32 {
		for i := 0; i < len(stmts); i += 1 {
			nd := nodes[stmts[i]]
			#partial switch nd.kind {
			case .If:
				if r := find_cbody_for_bases(list_get(nd.b), bases_var); r != 0 { return r }
				if r := find_cbody_for_bases(list_get(nd.c), bases_var); r != 0 { return r }
			case .Try:
				if r := find_cbody_for_bases(list_get(nd.a), bases_var); r != 0 { return r }
				for h in list_get(nd.b) {
					if r := find_cbody_for_bases(list_get(nodes[h].c), bases_var); r != 0 { return r }
				}
				if r := find_cbody_for_bases(list_get(nd.c), bases_var); r != 0 { return r }
				if r := find_cbody_for_bases(list_get(nd.d), bases_var); r != 0 { return r }
			case .Assign:
				if i + 1 < len(stmts) && nodes[nd.b].kind == .Call && nodes[nodes[nd.b].a].kind == .Name &&
				   intern_get(nodes[nodes[nd.b].a].a) == "__canopy_prepare" {
					pargs := list_get(nodes[nd.b].b)
					if len(pargs) >= 3 && nodes[pargs[2]].kind == .Name && nodes[pargs[2]].a == bases_var {
						nxt := nodes[stmts[i + 1]]
						if nxt.kind == .Expr_Stmt && nodes[nxt.a].kind == .Call && nodes[nodes[nxt.a].a].kind == .Name &&
						   rtc_body_name(nodes[nodes[nxt.a].a].a) {
							return nodes[nodes[nxt.a].a].a
						}
					}
				}
			}
		}
		return 0
	}
	cbody_name := find_cbody_for_bases(list_get(nodes[ld_modules[mi].root].a), bases_var)
	if cbody_name == 0 {
		return false
	}
	fn_node: u32 = 0
	for f in ld_funcs {
		if f.mi == mi && f.cls == 0 && f.name == cbody_name {
			fn_node = f.node
			break
		}
	}
	if fn_node == 0 || .Decorated in nodes[fn_node].flags || ld_cbody_is_opaque(mi, fn_node) {
		return false
	}
	_, _, _, cls_name, _ := ld_find_cbody_prep_meta(list_get(nodes[ld_modules[mi].root].a), cbody_name)
	if cls_name == 0 {
		return false
	}
	for it in list_get(nodes[tuple_expr].a) {
		if !ld_is_pure_base_expr(mi, it) {
			return false
		}
	}
	ck := ld_ref_key(mi, cls_name)
	ld_cls_deferrable[ck] = true
	ld_cls_def_pos[ck] = pos
	if ld_cbody_defines_init_subclass(fn_node) {
		ld_cls_has_init_subclass[ck] = true
	}
	append(&ld_deferred_globals, Ld_Def_Global{mi = mi, name = cls_name, expr = tuple_expr})
	return true
}

// Scans a non-opaque runtime class body (`__canopy_cbodyN_K(__canopy_nsN)`), deferring lifted method bodies
// until their attribute name (or dunder/protocol/reflection) becomes reachable in `ld_fixpoint`.
ld_scan_cbody_func :: proc(ctx: Ld_Ctx, fn_node: u32) -> bool {
	nd := nodes[fn_node]
	if !rtc_body_name(nd.a) || ld_cbody_is_opaque(ctx.mi, fn_node) {
		return false
	}
	_, _, _, cls_name, bases_node := ld_find_cbody_prep_meta(list_get(nodes[ld_modules[ctx.mi].root].a), nd.a)
	if cls_name != 0 && !(.Decorated in nd.flags) {
		bases_pure := true
		if bases_node != 0 {
			bn := nodes[bases_node]
			if bn.kind != .Tuple_Display {
				bases_pure = false
			} else {
				for it in list_get(bn.a) {
					if !ld_is_pure_base_expr(ctx.mi, it) {
						bases_pure = false
						break
					}
				}
			}
		}
		if bases_pure {
			ck := ld_ref_key(ctx.mi, cls_name)
			ld_cls_deferrable[ck] = true
			ld_cls_def_pos[ck] = nd.pos
			if ld_cbody_defines_init_subclass(fn_node) {
				ld_cls_has_init_subclass[ck] = true
			}
		}
	}
	params := list_get(nd.b)
	if len(params) < 3 {
		return false
	}
	ns_param := params[0]
	if !strings.has_prefix(intern_get(ns_param), "__canopy_ns") {
		return false
	}
	stmts := list_get(nd.c)
	if len(stmts) == 0 {
		return false
	}
	last := nodes[stmts[len(stmts) - 1]]
	if last.kind != .Return || last.a == 0 || nodes[last.a].kind != .Name || nodes[last.a].a != ns_param {
		return false
	}
	body_stmts := stmts[:len(stmts) - 1]
	for si := 0; si < len(body_stmts); si += 1 {
		s := body_stmts[si]
		if si + 1 < len(body_stmts) {
			s1 := nodes[s]
			s2_idx := si + 1
			expected_vrefs := 2
			ann_stmt_idx := -1
			if s1.kind == .Assign && s1.c == 0 && nodes[s1.a].kind == .Name && si + 3 < len(body_stmts) {
				ann_s := nodes[body_stmts[si + 1]]
				set_ann := nodes[body_stmts[si + 2]]
				if ann_s.kind == .Assign && ann_s.c == 0 && nodes[ann_s.a].kind == .Name &&
				   strings.has_prefix(intern_get(nodes[ann_s.a].a), "__canopy_ann") &&
				   nodes[ann_s.b].kind == .Call && nodes[nodes[ann_s.b].a].kind == .Name &&
				   intern_get(nodes[nodes[ann_s.b].a].a) == "__canopy_closure" &&
				   set_ann.kind == .Assign && set_ann.c == 0 && nodes[set_ann.a].kind == .Attribute &&
				   nodes[set_ann.a].b == intern("__annotate__") &&
				   nodes[nodes[set_ann.a].a].kind == .Name && nodes[nodes[set_ann.a].a].a == nodes[s1.a].a &&
				   nodes[set_ann.b].kind == .Name && nodes[set_ann.b].a == nodes[ann_s.a].a {
					s2_idx = si + 3
					expected_vrefs = 3
					ann_stmt_idx = si + 1
				}
			}
			s2 := nodes[body_stmts[s2_idx]]
			if s1.kind == .Assign && s1.c == 0 && nodes[s1.a].kind == .Name &&
			   nodes[s1.b].kind == .Call && nodes[nodes[s1.b].a].kind == .Name &&
			   intern_get(nodes[nodes[s1.b].a].a) == "__canopy_closure" &&
			   s2.kind == .Assign && s2.c == 0 && nodes[s2.a].kind == .Subscript &&
			   nodes[nodes[s2.a].a].kind == .Name && nodes[nodes[s2.a].a].a == ns_param &&
			   nodes[nodes[s2.a].b].kind == .Str_Lit {
				cargs := list_get(nodes[s1.b].b)
				vname := nodes[s1.a].a
				kname := nodes[s2.a].b
				kname_id := nodes[kname].a
				matched_rhs := false
				rhs2 := nodes[s2.b]
				scan_deco_expr: u32 = 0
				if rhs2.kind == .Name && rhs2.a == vname {
					matched_rhs = true
				} else if rhs2.kind == .Call && rhs2.c == 0 && len(list_get(rhs2.b)) == 1 &&
				          nodes[list_get(rhs2.b)[0]].kind == .Name && nodes[list_get(rhs2.b)[0]].a == vname {
					cal := nodes[rhs2.a]
					if cal.kind == .Name {
						ct := intern_get(cal.a)
						if (ct == "classmethod" || ct == "staticmethod" || ct == "property") && !ld_modules[ctx.mi].defined[cal.a] {
							matched_rhs = true
						}
					}
					if !matched_rhs && ld_is_safe_meth_wrapper(ctx.mi, rhs2.a, body_stmts) {
						matched_rhs = true
						scan_deco_expr = rhs2.a
					} else if cal.kind == .Attribute {
						at := intern_get(cal.b)
						if (at == "setter" || at == "getter" || at == "deleter") &&
						   nodes[cal.a].kind == .Subscript &&
						   nodes[nodes[cal.a].a].kind == .Name && nodes[nodes[cal.a].a].a == ns_param &&
						   nodes[nodes[cal.a].b].kind == .Str_Lit && nodes[nodes[cal.a].b].a == kname_id {
							matched_rhs = true
						}
					}
				}
				if matched_rhs && len(cargs) == 4 && nodes[cargs[0]].kind == .Name &&
				   pr_count_name_expr(s1.b, vname) == 0 &&
				   pr_count_name_stmts(body_stmts, vname, -1) == expected_vrefs {
					// Scan closure captures, defaults, and qualname (evaluated at class creation time),
					// but defer scanning the lifted method body until `kname_id` is reachable.
					ld_scan_expr(cargs[1])
					ld_scan_expr(cargs[2])
					ld_scan_expr(cargs[3])
					if scan_deco_expr != 0 {
						ld_scan_expr(scan_deco_expr)
					}
					if ann_stmt_idx >= 0 {
						ann_s := nodes[body_stmts[ann_stmt_idx]]
						ann_cargs := list_get(nodes[ann_s.b].b)
						if len(ann_cargs) == 4 && nodes[ann_cargs[0]].kind == .Name {
							ld_scan_expr(ann_cargs[1])
							ld_scan_expr(ann_cargs[2])
							ld_scan_expr(ann_cargs[3])
							ld_rt_meth_name[ld_ref_key(ctx.mi, nodes[ann_cargs[0]].a)] = intern("__annotations__")
							if cls_name != 0 {
								ld_rt_meth_cls[ld_ref_key(ctx.mi, nodes[ann_cargs[0]].a)] = cls_name
							}
						}
					}
					ld_rt_meth_name[ld_ref_key(ctx.mi, nodes[cargs[0]].a)] = kname_id
					if cls_name != 0 {
						ld_rt_meth_cls[ld_ref_key(ctx.mi, nodes[cargs[0]].a)] = cls_name
					}
					si = s2_idx
					continue
				}
			}
		}
		// Defer pure descriptor bindings like `__canopy_nsN["__class_getitem__"] = classmethod(_CallableGenericAlias)`
		// on a deferrable class until the owning class is reachable.
		if cls_name != 0 && ld_cls_deferrable[ld_ref_key(ctx.mi, cls_name)] {
			sn := nodes[s]
			if sn.kind == .Assign && sn.c == 0 && nodes[sn.a].kind == .Subscript &&
			   nodes[nodes[sn.a].a].kind == .Name && nodes[nodes[sn.a].a].a == ns_param &&
			   nodes[sn.b].kind == .Call && nodes[sn.b].c == 0 && nodes[nodes[sn.b].a].kind == .Name {
				ct := intern_get(nodes[nodes[sn.b].a].a)
				cargs := list_get(nodes[sn.b].b)
				if (ct == "classmethod" || ct == "staticmethod" || ct == "property") &&
				   !ld_modules[ctx.mi].defined[nodes[nodes[sn.b].a].a] &&
				   len(cargs) == 1 && nodes[cargs[0]].kind == .Name &&
				   ld_is_pure_container_expr(ctx.mi, cargs[0], sn.pos) {
					ld_scan_expr(nodes[sn.a].b)
					append(&ld_deferred_globals, Ld_Def_Global{mi = ctx.mi, name = cls_name, expr = cargs[0]})
					continue
				}
			}
		}
		ld_scan_stmt(ctx, s)
		if ld_guarded_abort || ld_stmt_terminates(ctx.mi, s) {
			break
		}
	}
	return true
}

ld_scan_func :: proc(i: int) {
	f := ld_funcs[i]
	ld_funcs[i].scanned = true
	saved_source, saved_path, saved_cur := ld_enter(f.mi)
	saved_depth, saved_sh := ld_func_depth, ld_shadows_globals
	ld_func_depth += 1
	ld_shadows_globals = ld_func_binds_globals(f.node)
	clear(&ld_fn_mod_vars)
	ctx := Ld_Ctx{mi = f.mi, func = f.node, top = f.top, depth = 1}
	if !ld_scan_cbody_func(ctx, f.node) {
		ld_scan_stmts(ctx, nodes[f.node].c)
	}
	clear(&ld_fn_mod_vars)
	ld_func_depth, ld_shadows_globals = saved_depth, saved_sh
	ld_leave(saved_source, saved_path, saved_cur)
}

ld_ref_key :: proc(mi: int, name: u32) -> u64 {
	return u64(mi) << 32 | u64(name)
}

Ld_Imp_Edge :: struct {
	site_mi: int,
	kind:    Ld_Bind_Kind,
	attr:    u32,
	name:    u32,
}

ld_sites_gen:           int
ld_importers_gen:       int
ld_importers_full_rebuild: bool
ld_importers_by_target: map[int][dynamic]Ld_Imp_Edge
ld_own_aliases:         map[int][dynamic]Ld_Alias_Entry
ld_pending_sites:       [dynamic]u32
ld_chain_watchers:      map[u64][dynamic]int
ld_dirty_chains:        [dynamic]int
ld_last_mod_count:      int

Ld_Alias_Entry :: struct {
	name:   u32,
	target: int,
}

Ld_Alias_Work :: struct {
	site_mi: int,
	name:    u32,
	target:  int,
	depth:   int,
}

ld_watch_chain :: proc(key: u64, ci: int) {
	if list, ok := &ld_chain_watchers[key]; ok {
		if len(list^) == 0 || list[len(list^) - 1] != ci {
			append(list, ci)
		}
		return
	}
	wl := make([dynamic]int, 0, 2)
	append(&wl, ci)
	ld_chain_watchers[key] = wl
}

ld_notify_chain_watchers :: proc(key: u64) {
	if list, ok := ld_chain_watchers[key]; ok {
		for ci in list {
			append(&ld_dirty_chains, ci)
		}
	}
}

ld_add_site_alias :: proc(site_mi: int, name: u32, target: int, own_aliases: ^map[int][dynamic]Ld_Alias_Entry) -> bool {
	key := ld_ref_key(site_mi, name)
	if existing, ok := ld_mod_aliases_by_site[key]; ok {
		for t in existing {
			if t == target {
				return false
			}
		}
	} else {
		ld_mod_aliases_by_site[key] = make([dynamic]int, 0, 2)
	}
	append(&ld_mod_aliases_by_site[key], target)
	if site_mi not_in own_aliases^ {
		own_aliases[site_mi] = make([dynamic]Ld_Alias_Entry, 0, 4)
	}
	append(&own_aliases[site_mi], Ld_Alias_Entry{name = name, target = target})
	if target not_in ld_importers_by_target {
		ld_importers_by_target[target] = make([dynamic]Ld_Imp_Edge, 0, 4)
	}
	append(&ld_importers_by_target[target], Ld_Imp_Edge{site_mi = site_mi, kind = .Alias, name = name})
	ld_notify_chain_watchers(key)
	return true
}

ld_propagate_aliases :: proc(queue: ^[dynamic]Ld_Alias_Work) {
	for head := 0; head < len(queue^); head += 1 {
		w := queue[head]
		if w.depth >= 6 {
			continue
		}
		if edges, ok := ld_importers_by_target[w.site_mi]; ok {
			for e in edges {
				if e.kind == .Attr && e.attr == w.name {
					if ld_add_site_alias(e.site_mi, e.name, w.target, &ld_own_aliases) {
						append(queue, Ld_Alias_Work{site_mi = e.site_mi, name = e.name, target = w.target, depth = w.depth + 1})
					}
				} else if e.kind == .Star {
					if ld_add_site_alias(e.site_mi, w.name, w.target, &ld_own_aliases) {
						append(queue, Ld_Alias_Work{site_mi = e.site_mi, name = w.name, target = w.target, depth = w.depth + 1})
					}
				}
			}
		}
	}
}

ld_ensure_importers :: proc() {
	if ld_importers_gen == ld_sites_gen {
		return
	}
	queue := make([dynamic]Ld_Alias_Work, 0, 32, context.temp_allocator)
	if ld_importers_full_rebuild {
		clear(&ld_importers_by_target)
		clear(&ld_mod_aliases_by_site)
		clear(&ld_own_aliases)
		clear(&ld_resolved_mod_attrs)
		clear(&ld_chain_escaped_mods)
		clear(&ld_chain_watchers)
		clear(&ld_dirty_chains)
		clear(&ld_pending_sites)
		ld_chains_resolved = 0
		ld_esc_names_resolved = 0
		ld_last_mod_count = len(ld_modules)
		ld_importers_full_rebuild = false
		for _, site in ld_sites {
			for b in site.binds {
				if b.kind == .Alias {
					if ld_add_site_alias(site.mi, b.name, b.target, &ld_own_aliases) {
						append(&queue, Ld_Alias_Work{site_mi = site.mi, name = b.name, target = b.target, depth = 0})
					}
					continue
				}
				if b.kind != .Attr && b.kind != .Star {
					continue
				}
				if b.target not_in ld_importers_by_target {
					ld_importers_by_target[b.target] = make([dynamic]Ld_Imp_Edge, 0, 4)
				}
				edges := &ld_importers_by_target[b.target]
				append(edges, Ld_Imp_Edge{site_mi = site.mi, kind = b.kind, attr = b.attr, name = b.name})
			}
		}
		ld_propagate_aliases(&queue)
		ld_importers_gen = ld_sites_gen
		return
	}
	for stmt in ld_pending_sites {
		site, exists := ld_sites[stmt]
		if !exists {
			continue
		}
		for b in site.binds {
			if b.kind == .Alias {
				if ld_add_site_alias(site.mi, b.name, b.target, &ld_own_aliases) {
					append(&queue, Ld_Alias_Work{site_mi = site.mi, name = b.name, target = b.target, depth = 0})
				}
				continue
			}
			if b.kind != .Attr && b.kind != .Star {
				continue
			}
			if b.target not_in ld_importers_by_target {
				ld_importers_by_target[b.target] = make([dynamic]Ld_Imp_Edge, 0, 4)
			}
			edges := &ld_importers_by_target[b.target]
			append(edges, Ld_Imp_Edge{site_mi = site.mi, kind = b.kind, attr = b.attr, name = b.name})
			if b.kind == .Attr {
				if targets, ok := ld_mod_aliases_by_site[ld_ref_key(b.target, b.attr)]; ok {
					for t in targets {
						if ld_add_site_alias(site.mi, b.name, t, &ld_own_aliases) {
							append(&queue, Ld_Alias_Work{site_mi = site.mi, name = b.name, target = t, depth = 1})
						}
					}
				}
			} else if b.kind == .Star {
				if entries, ok := ld_own_aliases[b.target]; ok {
					for ae in entries {
						if ld_add_site_alias(site.mi, ae.name, ae.target, &ld_own_aliases) {
							append(&queue, Ld_Alias_Work{site_mi = site.mi, name = ae.name, target = ae.target, depth = 1})
						}
					}
				}
			}
		}
	}
	clear(&ld_pending_sites)
	ld_propagate_aliases(&queue)
	ld_importers_gen = ld_sites_gen
}

ld_resolve_one_chain :: proc(ci: int) {
	if ci < 0 || ci >= len(ld_attr_chains) {
		return
	}
	ch := ld_attr_chains[ci]
	base_key := ld_ref_key(ch.mi, ch.base)
	ld_watch_chain(base_key, ci)
	starts, ok := ld_mod_aliases_by_site[base_key]
	if !ok || len(starts) == 0 {
		return
	}
	cur_mods := make([dynamic]int, 0, len(starts), context.temp_allocator)
	for m in starts {
		append(&cur_mods, m)
	}
	for seg in ch.segs {
		next_mods := make([dynamic]int, 0, 2, context.temp_allocator)
		for m in cur_mods {
			sk := ld_ref_key(m, seg)
			ld_watch_chain(sk, ci)
			ld_resolved_mod_attrs[sk] = true
			if sub, is_sub := ld_child_module(m, seg); is_sub {
				append(&next_mods, sub)
			}
			if aliased, has_a := ld_mod_aliases_by_site[sk]; has_a {
				for t in aliased {
					append(&next_mods, t)
				}
			}
		}
		cur_mods = next_mods
		if len(cur_mods) == 0 {
			break
		}
	}
	if ch.as_val && len(cur_mods) > 0 {
		for m in cur_mods {
			ld_chain_escaped_mods[m] = true
		}
	}
}

ld_sync_attr_reach :: proc() {
	ld_ensure_importers()
	if len(ld_modules) > ld_last_mod_count {
		for mi in ld_last_mod_count ..< len(ld_modules) {
			p := ld_modules[mi].parent
			if p >= 0 {
				leaf := ld_modules[mi].name_text
				if dot := strings.last_index_byte(leaf, '.'); dot >= 0 {
					leaf = leaf[dot + 1:]
				}
				ld_notify_chain_watchers(ld_ref_key(p, intern(leaf)))
			}
		}
		ld_last_mod_count = len(ld_modules)
	}
	if len(ld_dirty_chains) > 0 {
		for i := 0; i < len(ld_dirty_chains); i += 1 {
			ld_resolve_one_chain(ld_dirty_chains[i])
		}
		clear(&ld_dirty_chains)
	}
	for ld_chains_resolved < len(ld_attr_chains) {
		ci := ld_chains_resolved
		ld_chains_resolved += 1
		ld_resolve_one_chain(ci)
	}
	for ld_esc_names_resolved < len(ld_escaped_mod_names) {
		en := ld_escaped_mod_names[ld_esc_names_resolved]
		ld_esc_names_resolved += 1
		if target, ok := ld_by_name[intern(en.name)]; ok {
			ld_chain_escaped_mods[target] = true
		}
	}
	refl_total := len(ld_mod_refl_exprs) + len(ld_mod_refl_chains) + len(ld_mod_refl_names)
	if refl_total > 0 && (ld_mod_refl_sync_gen != ld_importers_gen || ld_mod_refl_sync_mods != len(ld_modules) || ld_mod_refl_sync_n != refl_total) {
		for rk in ld_mod_refl_exprs {
			if starts, ok := ld_mod_aliases_by_site[ld_ref_key(rk.mi, rk.base)]; ok {
				for m in starts {
					if !ld_allows_c_fallback(m) || !ld_allows_c_fallback(rk.mi) {
						ld_mod_all_attrs[m] = true
					}
				}
			}
		}
		for ch in ld_mod_refl_chains {
			starts, ok := ld_mod_aliases_by_site[ld_ref_key(ch.mi, ch.base)]
			if !ok || len(starts) == 0 {
				continue
			}
			cur_mods := make([dynamic]int, 0, len(starts), context.temp_allocator)
			for m in starts {
				append(&cur_mods, m)
			}
			for seg in ch.segs {
				next_mods := make([dynamic]int, 0, 2, context.temp_allocator)
				for m in cur_mods {
					if sub, is_sub := ld_child_module(m, seg); is_sub {
						append(&next_mods, sub)
					}
					if aliased, has_a := ld_mod_aliases_by_site[ld_ref_key(m, seg)]; has_a {
						for t in aliased {
							append(&next_mods, t)
						}
					}
				}
				cur_mods = next_mods
				if len(cur_mods) == 0 {
					break
				}
			}
			for m in cur_mods {
				if !ld_allows_c_fallback(m) || !ld_allows_c_fallback(ch.mi) {
					ld_mod_all_attrs[m] = true
				}
			}
		}
		for rname in ld_mod_refl_names {
			if target, ok := ld_by_name[intern(rname.name)]; ok {
				if !ld_allows_c_fallback(target) || !ld_allows_c_fallback(rname.mi) {
					ld_mod_all_attrs[target] = true
				}
			}
		}
		ld_mod_refl_sync_gen = ld_importers_gen
		ld_mod_refl_sync_mods = len(ld_modules)
		ld_mod_refl_sync_n = refl_total
	}
}

// Has module `mi` escaped as a first-class value (assigned, passed as an argument, returned,
// stored in a container, looked up via sys.modules / import_module, or self-replaced)?
// Only an escaped module can have its attributes reached through an unqualified `x.attr` access.
ld_mod_escaped :: proc(mi: int) -> bool {
	ld_sync_attr_reach()
	if ld_direct_escaped_mods[mi] || ld_chain_escaped_mods[mi] || ld_modules[mi].self_replaced {
		return true
	}
	if edges, ok := ld_importers_by_target[mi]; ok {
		for e in edges {
			if e.kind != .Alias {
				continue
			}
			if ld_val_names[ld_ref_key(e.site_mi, e.name)] {
				return true
			}
			if pedges, pok := ld_importers_by_target[e.site_mi]; pok {
				for pe in pedges {
					if pe.kind == .Alias && ld_name_attr_vals[Ld_Attr_Key{pe.site_mi, pe.name, e.name}] {
						return true
					}
				}
			}
		}
	}
	if p := ld_modules[mi].parent; p >= 0 {
		leaf := ld_modules[mi].name_text
		if dot := strings.last_index_byte(leaf, '.'); dot >= 0 {
			leaf = leaf[dot + 1:]
		}
		leaf_id := intern(leaf)
		if pedges, pok := ld_importers_by_target[p]; pok {
			for pe in pedges {
				if pe.kind == .Alias && ld_name_attr_vals[Ld_Attr_Key{pe.site_mi, pe.name, leaf_id}] {
					return true
				}
			}
		}
	}
	return false
}

// Is the global `name` of module `mi` read as a plain name inside `mi`, or imported by name (`from mi import name`, `from mi import *`) into a
// module that reads it, or accessed on an alias of `mi` (`alias.name`, `pkg.mi.name`)?
// Both plain names and attribute accesses are qualified by module: an unrelated `x.main` (such as `pytest.main`) reaches no `random.main`.
ld_mod_ref :: proc(mi: int, name: u32, depth: int) -> bool {
	if depth == 0 {
		ld_sync_attr_reach()
	}
	if ld_globals_mods[mi] || ld_mod_all_attrs[mi] || ld_mod_refs[ld_ref_key(mi, name)] || ld_resolved_mod_attrs[ld_ref_key(mi, name)] ||
	   (ld_mod_escaped(mi) && (ld_user_computed_refl || (ld_lib_computed_refl && !ld_allows_c_fallback(mi)) || ld_attr_refs[name] || ld_matches_attr_prefix(name))) {
		return true
	}
	if depth >= 6 {
		return false
	}
	if edges, ok := ld_importers_by_target[mi]; ok {
		for e in edges {
			if e.kind == .Attr && e.attr == name && ld_mod_ref(e.site_mi, e.name, depth + 1) {
				return true
			}
			if e.kind == .Star && ld_mod_ref(e.site_mi, name, depth + 1) {
				return true
			}
			if e.kind == .Alias && ld_name_attr_refs[Ld_Attr_Key{e.site_mi, e.name, name}] {
				return true
			}
		}
	}
	return false
}

ld_top_pkg :: proc(name: string) -> string {
	if dot := strings.index_byte(name, '.'); dot >= 0 {
		return name[:dot]
	}
	return name
}

// Verified third-party files whose computed getattr/hasattr only reads data/properties/action-targets
// or constant globals rather than invoking arbitrary cross-module methods with lazy imports.
ld_is_non_method_site_refl :: proc(path: string) -> bool {
	if !strings.contains(path, "site-packages") {
		return false
	}
	suffixes := [?]string{
		"textual/app.py", "textual/_animator.py", "textual/css/scalar_animation.py",
		"textual/css/_style_properties.py", "textual/css/styles.py", "textual/css/stylesheet.py",
		"textual/message_pump.py", "textual/widget.py", "textual/reactive.py", "textual/dom.py", "textual/widgets/__init__.py",
		"rich/repr.py", "rich/protocol.py", "typing_extensions.py",
	}
	for s in suffixes {
		if strings.has_suffix(path, s) {
			return true
		}
	}
	return false
}

ld_mod_needs_getattr :: proc(mi: int) -> bool {
	ld_sync_attr_reach()
	if ld_mod_escaped(mi) {
		return true
	}
	if edges, ok := ld_importers_by_target[mi]; ok {
		for e in edges {
			if e.kind == .Attr {
				if _, is_sub := ld_child_module(mi, e.attr); !is_sub && !ld_modules[mi].uncond_defs[e.attr] {
					return true
				}
			} else if e.kind == .Alias {
				for k in ld_name_attr_refs {
					if k.mi == e.site_mi && k.base == e.name {
						if _, is_sub := ld_child_module(mi, k.attr); !is_sub && !ld_modules[mi].uncond_defs[k.attr] {
							return true
						}
					}
				}
			}
		}
	}
	for rk in ld_resolved_mod_attrs {
		if int(rk >> 32) == mi {
			attr := u32(rk & 0xffffffff)
			if _, is_sub := ld_child_module(mi, attr); !is_sub && !ld_modules[mi].uncond_defs[attr] {
				return true
			}
		}
	}
	return false
}

ld_cls_reachable :: proc(mi: int, cls_name: u32) -> bool {
	if cls_name == 0 || !ld_cls_deferrable[ld_ref_key(mi, cls_name)] {
		return true
	}
	if ld_all_reachable || ld_globals_mods[mi] ||
	   (ld_user_eval_exec && !ld_allows_c_fallback(mi)) ||
	   ld_has_subclasses_refl {
		return true
	}
	if ld_mod_escaped(mi) && (ld_mod_computed_refl[mi] || ld_pkg_computed_refl[ld_top_pkg(ld_modules[mi].name_text)]) {
		return true
	}
	return ld_mod_ref(mi, cls_name, 0)
}

ld_func_reachable :: proc(f: Ld_Func) -> bool {
	if ld_all_reachable || ld_globals_mods[f.mi] || (ld_user_eval_exec && !ld_allows_c_fallback(f.mi)) || (f.cls != 0 && ld_modules[f.mi].name_text == "codecs") {
		return true
	}
	if f.cls == 0 {
		if ld_mod_getattr_fn[ld_ref_key(f.mi, f.name)] || intern_get(f.name) == "__getattr__" {
			return ld_mod_needs_getattr(f.mi) || ld_mod_ref(f.mi, f.name, 0)
		}
		if kname, is_rt := ld_rt_meth_name[ld_ref_key(f.mi, f.name)]; is_rt {
			if cls_nm, has_cls := ld_rt_meth_cls[ld_ref_key(f.mi, f.name)]; has_cls && !ld_cls_reachable(f.mi, cls_nm) {
				return false
			}
			if ld_user_computed_refl || ld_mod_computed_refl[f.mi] || ld_pkg_computed_refl[ld_top_pkg(ld_modules[f.mi].name_text)] || (ld_lib_computed_refl && !ld_allows_c_fallback(f.mi)) {
				return true
			}
			return ld_is_implicit_dunder(kname) || ld_is_implicit_protocol_method(kname) ||
				ld_attr_refs[kname] || ld_matches_attr_prefix(kname) || ld_mod_ref(f.mi, f.name, 0)
		}
		return (ld_mod_escaped(f.mi) && ld_attr_refs[f.name]) || ld_mod_ref(f.mi, f.name, 0)
	}
	if !ld_cls_reachable(f.mi, f.cls) {
		return false
	}
	if ld_user_computed_refl || ld_mod_computed_refl[f.mi] || ld_pkg_computed_refl[ld_top_pkg(ld_modules[f.mi].name_text)] || (ld_lib_computed_refl && !ld_allows_c_fallback(f.mi)) {
		return true
	}
	return ld_is_implicit_dunder(f.name) || ld_is_implicit_protocol_method(f.name) ||
		ld_attr_refs[f.name] || ld_matches_attr_prefix(f.name) || ld_mod_refs[ld_ref_key(f.mi, f.name)]
}

// Scan the bodies of the functions that the names seen so far can reach, until nothing new is reached.
ld_fixpoint :: proc() {
	for {
		changed := false
		for i := 0; i < len(ld_deferred_globals); i += 1 {
			dg := &ld_deferred_globals[i]
			if dg.scanned {
				continue
			}
			if ld_all_reachable || ld_globals_mods[dg.mi] || ld_mod_ref(dg.mi, dg.name, 0) ||
			   (ld_mod_escaped(dg.mi) && (ld_mod_computed_refl[dg.mi] || ld_pkg_computed_refl[ld_top_pkg(ld_modules[dg.mi].name_text)])) ||
			   (ld_cls_deferrable[ld_ref_key(dg.mi, dg.name)] && ld_cls_reachable(dg.mi, dg.name)) {
				dg.scanned = true
				saved_source, saved_path, saved_cur := ld_enter(dg.mi)
				ld_scan_expr(dg.expr)
				ld_leave(saved_source, saved_path, saved_cur)
				changed = true
			}
		}
		if len(ld_deferred_lazy) > 0 {
			ready_lazy := make([dynamic]int, 0, 8)
			for i := 0; i < len(ld_deferred_lazy); i += 1 {
				ls := &ld_deferred_lazy[i]
				if ls.scanned {
					continue
				}
				demanded := ld_all_reachable || ld_globals_mods[ls.ctx.mi] || ld_mod_escaped(ls.ctx.mi)
				if !demanded {
					for nm in ls.names {
						if ld_mod_ref(ls.ctx.mi, nm, 0) {
							demanded = true
							break
						}
					}
				}
				if demanded {
					append(&ready_lazy, i)
				}
			}
			if len(ready_lazy) > 0 {
				ld_prefetch_lazy_sites(ready_lazy[:])
				for li in ready_lazy {
					ls := &ld_deferred_lazy[li]
					if ls.scanned {
						continue
					}
					ls.scanned = true
					saved_source, saved_path, saved_cur := ld_enter(ls.ctx.mi)
					ld_resolve_site(ls.ctx, ls.stmt)
					ld_leave(saved_source, saved_path, saved_cur)
					changed = true
				}
			}
			delete(ready_lazy)
		}
		if par_worker_count() > 1 {
			batch := make([dynamic]int, 0, 32, context.temp_allocator)
			for i := 0; i < len(ld_funcs); i += 1 {
				if !ld_funcs[i].scanned && ld_func_reachable(ld_funcs[i]) {
					append(&batch, i)
				}
			}
			if len(batch) > 0 {
				ld_prefetch_funcs(batch[:])
			}
		}
		for i := 0; i < len(ld_funcs); i += 1 {
			if ld_funcs[i].scanned || !ld_func_reachable(ld_funcs[i]) {
				continue
			}
			ld_scan_func(i)
			changed = true
		}
		if !changed {
			break
		}
	}
}

ld_has_import :: proc(ref: u32) -> bool {
	for s in list_get(ref) {
		nd := nodes[s]
		#partial switch nd.kind {
		case .Import, .Import_From:
			return true
		case .If:
			if ld_has_import(nd.b) || ld_has_import(nd.c) {
				return true
			}
		case .While:
			if ld_has_import(nd.b) {
				return true
			}
		case .For:
			if ld_has_import(nd.c) {
				return true
			}
		case .Try:
			if ld_has_import(nd.a) || ld_has_import(nd.c) || ld_has_import(nd.d) {
				return true
			}
			for h in list_get(nd.b) {
				if ld_has_import(nodes[h].c) {
					return true
				}
			}
		case .Func_Def:
			if ld_has_import(nd.c) {
				return true
			}
		}
	}
	return false
}

ld_names_import_error :: proc(n: u32) -> bool {
	nd := nodes[n]
	#partial switch nd.kind {
	case .Name:
		text := intern_get(nd.a)
		return text == "ImportError" || text == "ModuleNotFoundError" || text == "Exception" || text == "BaseException"
	case .Tuple_Display:
		for item in list_get(nd.a) {
			if ld_names_import_error(item) {
				return true
			}
		}
	}
	return false
}

ld_catches_import_error :: proc(nd: Node) -> bool {
	for h in list_get(nd.b) {
		typ := nodes[h].a
		if typ == 0 || ld_names_import_error(typ) {
			return true
		}
	}
	return false
}

// Does the first ImportError handler of `try` unconditionally end with a `raise` (e.g. PIL/Image.py or numpy/_core/__init__.py
// re-raising when their required C extension is absent)?
ld_import_handler_reraises :: proc(nd: Node) -> bool {
	for h in list_get(nd.b) {
		typ := nodes[h].a
		if typ == 0 || ld_names_import_error(typ) {
			stmts := list_get(nodes[h].c)
			return len(stmts) > 0 && nodes[stmts[len(stmts) - 1]].kind == .Raise
		}
	}
	return false
}

// Does the body of a `try` always raise at an import whose site already failed at compile time: a missing module, or a C
// module without a native core that a CPython Lib module guards with `except ImportError`? Then CPython never runs the
// `else:` clause of that `try`, so an import in it (operator.py's `else: from _operator import __doc__`) is dead code.
ld_body_raises_at_import :: proc(body: u32) -> bool {
	for s in list_get(body) {
		kind := nodes[s].kind
		if kind == .Import || kind == .Import_From {
			if site, known := ld_sites[s]; known && site.err_class != "" {
				return true
			}
		}
	}
	return false
}

// If the body of a `try` raises at an import due to a missing host external C library, return its EXT_RT_UNITS index, else -1.
ld_body_ext_missing :: proc(body: u32) -> int {
	for s in list_get(body) {
		nd := nodes[s]
		kind := nd.kind
		if kind == .Import || kind == .Import_From {
			if site, known := ld_sites[s]; known && site.ext_missing > 0 {
				return site.ext_missing - 1
			}
		} else if kind == .If && nd.c != 0 {
			b_ext := ld_body_ext_missing(nd.b)
			c_ext := ld_body_ext_missing(nd.c)
			if b_ext >= 0 && c_ext >= 0 {
				return b_ext
			}
		}
	}
	return -1
}

// Is the body of a `try` only imports of native cores, every name of which the core exports? Then it cannot raise ImportError and CPython
// never runs the `except` handler (abc.py: `from _abc import ...` with `from _py_abc import ...` as the handler).
ld_body_cannot_fail_at_import :: proc(body: u32) -> bool {
	stmts := list_get(body)
	if len(stmts) == 0 {
		return false
	}
	for s in stmts {
		kind := nodes[s].kind
		if kind == .Assign && nodes[nodes[s].a].kind == .Name && nodes[nodes[s].b].kind == .Name {
			continue // the assignment to a global that closures.odin puts after a function-level `from m import n as g` (`global g`)
		}
		if kind != .Import && kind != .Import_From {
			return false
		}
		site, known := ld_sites[s]
		if !known || site.err_class != "" || len(site.binds) == 0 {
			return false
		}
		for b in site.binds {
			if b.kind != .Native {
				return false
			}
			idx := native_find(intern_get(b.native))
			if idx < 0 {
				return false
			}
			if b.star || b.attr == 0 {
				continue
			}
			found := false
			for e in NATIVE_MODULES[idx].exports {
				if e == intern_get(b.attr) {
					found = true
				}
			}
			if !found {
				for h in NATIVE_MODULES[idx].hidden {
					if h == intern_get(b.attr) {
						found = true
					}
				}
			}
			if !found {
				return false
			}
		}
	}
	return true
}

ld_scan_params :: proc(ref: u32) {
	params := list_get(ref)
	for k := 0; k + 2 < len(params); k += 3 {
		annotation, default := param_split(params[k + 1])
		ld_scan_expr(annotation)
		ld_scan_expr(default)
	}
}

ld_resolve_esc_mod_name :: proc(mi: int, raw: string) -> string {
	if len(raw) == 0 || raw[0] != '.' {
		return raw
	}
	dots := 0
	for dots < len(raw) && raw[dots] == '.' {
		dots += 1
	}
	pkg := ld_modules[mi].pkg
	if pkg == "" {
		return ""
	}
	for _ in 1 ..< dots {
		if dot := strings.last_index_byte(pkg, '.'); dot >= 0 {
			pkg = pkg[:dot]
		} else {
			return ""
		}
	}
	rest := raw[dots:]
	if rest == "" {
		return pkg
	}
	return strings.concatenate({pkg, ".", rest})
}

ld_scan_target :: proc(n: u32) {
	if n == 0 {
		return
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Name:
		return
	case .Starred:
		ld_scan_target(nd.a)
	case .Tuple_Display, .List_Display:
		for item in list_get(nd.a) {
			ld_scan_target(item)
		}
	case .Subscript:
		if !ld_shadows_globals && ld_is_globals_call(nd.a) {
			ld_scan_expr(nd.b)
			return
		}
		if nodes[nd.a].kind == .Name && ld_pure_dict_globals[ld_ref_key(max(ld_cur, 0), nodes[nd.a].a)] {
			ld_scan_expr(nd.b)
			return
		}
		ld_scan_expr(n, false)
	case:
		ld_scan_expr(n, false)
	}
}

// Returns true if any statement in `ref` may bind/rebind/delete `nm` (conservatively).
ld_block_binds_name :: proc(ref: u32, nm: u32) -> bool {
	target_binds :: proc(t: u32, nm: u32) -> bool {
		if t == 0 {
			return false
		}
		tn := nodes[t]
		#partial switch tn.kind {
		case .Name:
			return tn.a == nm
		case .Starred:
			return target_binds(tn.a, nm)
		case .Tuple_Display, .List_Display:
			for it in list_get(tn.a) {
				if target_binds(it, nm) {
					return true
				}
			}
		}
		return false
	}
	for s in list_get(ref) {
		sn := nodes[s]
		#partial switch sn.kind {
		case .Assign:
			if target_binds(sn.a, nm) { return true }
			for t in list_get(sn.c) {
				if target_binds(t, nm) { return true }
			}
		case .Aug_Assign, .Ann_Assign:
			if target_binds(sn.a, nm) { return true }
		case .Del:
			for t in list_get(sn.a) {
				if target_binds(t, nm) { return true }
			}
		case .For:
			if target_binds(sn.a, nm) || ld_block_binds_name(sn.c, nm) { return true }
		case .If:
			if ld_block_binds_name(sn.b, nm) || ld_block_binds_name(sn.c, nm) { return true }
		case .While:
			if ld_block_binds_name(sn.b, nm) { return true }
		case .Try:
			if ld_block_binds_name(sn.a, nm) || ld_block_binds_name(sn.c, nm) || ld_block_binds_name(sn.d, nm) { return true }
			for h in list_get(sn.b) {
				if nodes[h].b == nm || ld_block_binds_name(nodes[h].c, nm) { return true }
			}
		case .Func_Def, .Class_Def:
			if sn.a == nm { return true }
		case .Import, .Import_From:
			return true
		}
	}
	return false
}

// Extracts `(var_id, prefixes)` from `var.startswith("pfx")`, `var.startswith(("p1", "p2"))`,
// `var[:N] == "pfx"`, or an `and`-conjunction containing one.
ld_extract_if_str_prefixes :: proc(cond: u32) -> (u32, []string) {
	is_specific_prefix :: proc(s: string) -> bool {
		if len(s) < 2 {
			return false
		}
		for i := 0; i < len(s); i += 1 {
			c := s[i]
			if (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') {
				return true
			}
		}
		return false
	}
	if cond == 0 {
		return 0, nil
	}
	c := nodes[cond]
	if c.kind == .Bool_Op && c.op == .And {
		if v, p := ld_extract_if_str_prefixes(c.a); v != 0 {
			return v, p
		}
		return ld_extract_if_str_prefixes(c.b)
	}
	if c.kind == .Call && c.c == 0 && nodes[c.a].kind == .Attribute &&
	   nodes[nodes[c.a].a].kind == .Name && intern_get(nodes[c.a].b) == "startswith" {
		args := list_get(c.b)
		if len(args) == 1 {
			sa := nodes[args[0]]
			if sa.kind == .Str_Lit && is_specific_prefix(intern_get(sa.a)) {
				res := make([]string, 1, context.temp_allocator)
				res[0] = intern_get(sa.a)
				return nodes[c.a].a, res
			}
			if sa.kind == .Tuple_Display {
				items := list_get(sa.a)
				if len(items) > 0 {
					res := make([]string, len(items), context.temp_allocator)
					all_ok := true
					for it, idx in items {
						if nodes[it].kind != .Str_Lit || !is_specific_prefix(intern_get(nodes[it].a)) {
							all_ok = false
							break
						}
						res[idx] = intern_get(nodes[it].a)
					}
					if all_ok {
						return nodes[c.a].a, res
					}
				}
			}
		}
	}
	if c.kind == .Compare {
		words := list_get(c.b)
		if len(words) == 2 && Op(words[0]) == .Eq && nodes[words[1]].kind == .Str_Lit {
			pfx := intern_get(nodes[words[1]].a)
			if is_specific_prefix(pfx) && nodes[c.a].kind == .Subscript && nodes[nodes[c.a].a].kind == .Name {
				sl := nodes[nodes[c.a].b]
				if sl.kind == .Slice && sl.a == 0 && sl.c == 0 && sl.b != 0 && nodes[sl.b].kind == .Int_Lit &&
				   .Big_Lit not_in nodes[sl.b].flags && nodes[sl.b].b == 0 && int(nodes[sl.b].a) == len(pfx) {
					res := make([]string, 1, context.temp_allocator)
					res[0] = pfx
					return nodes[nodes[c.a].a].a, res
				}
			}
		}
	}
	return 0, nil
}

ld_mark_refl_target_mod :: proc(cur: int, target: u32) {
	if target == 0 {
		return
	}
	tn := nodes[target]
	if tn.kind == .Name {
		append(&ld_mod_refl_exprs, Ld_Attr_Key{cur, tn.a, 0})
		return
	}
	if tn.kind == .Subscript && nodes[tn.a].kind == .Attribute && intern_get(nodes[tn.a].b) == "modules" {
		if nodes[tn.b].kind == .Str_Lit {
			resolved := ld_resolve_esc_mod_name(cur, intern_get(nodes[tn.b].a))
			if resolved != "" {
				append(&ld_mod_refl_names, Ld_Esc_Name{mi = cur, name = resolved})
			}
		} else if nodes[tn.b].kind == .Name && nodes[tn.b].a == u32(Name_Id.Dunder_Name) {
			ld_mod_all_attrs[cur] = true
		}
		return
	}
	if tn.kind == .Attribute {
		rev := make([dynamic]u32, 0, 4, context.temp_allocator)
		cur_n := target
		for nodes[cur_n].kind == .Attribute {
			append(&rev, nodes[cur_n].b)
			cur_n = nodes[cur_n].a
		}
		if nodes[cur_n].kind == .Name {
			segs := make([dynamic]u32, len(rev))
			for i := 0; i < len(rev); i += 1 {
				segs[i] = rev[len(rev) - 1 - i]
			}
			append(&ld_mod_refl_chains, Ld_Attr_Chain{mi = cur, base = nodes[cur_n].a, segs = segs})
		}
	}
}

// Returns true if `e` looks up a module object directly (sys.modules[...], sys.modules.get(...),
// import_module(...), or __import__(...)).
ld_is_sys_modules_lookup :: proc(e: u32) -> bool {
	if e == 0 {
		return false
	}
	en := nodes[e]
	if en.kind == .Subscript && nodes[en.a].kind == .Attribute && intern_get(nodes[en.a].b) == "modules" {
		return true
	}
	if en.kind == .Call {
		cal := nodes[en.a]
		if cal.kind == .Attribute && intern_get(cal.b) == "get" &&
		   nodes[cal.a].kind == .Attribute && intern_get(nodes[cal.a].b) == "modules" {
			return true
		}
		if cal.kind == .Name && (intern_get(cal.a) == "import_module" || intern_get(cal.a) == "__import__") {
			return true
		}
		if cal.kind == .Attribute && (intern_get(cal.b) == "import_module" || intern_get(cal.b) == "__import__") {
			return true
		}
	}
	return false
}

ld_scan_expr :: proc(n: u32, as_val := true) {
	if n == 0 {
		return
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit:
		return
	case .Name:
		cur := max(ld_cur, 0)
		ld_refs[nd.a] = true
		ld_mod_refs[ld_ref_key(cur, nd.a)] = true
		if as_val {
			ld_val_names[ld_ref_key(cur, nd.a)] = true
		}
		if as_val && !ld_in_all_assign {
			nm := intern_get(nd.a)
			if nm == "__import__" || nm == "import_module" {
				ld_has_dyn_import = true
			} else if (nm == "eval" || nm == "exec") && !ld_is_safe_lib_eval_path(ld_modules[cur].path) {
				ld_has_unsafe_eval_exec = true
			}
			is_mod_globals := (nm == "globals" && !ld_shadows_globals) ||
				((nm == "locals" || nm == "dir") && ld_func_depth == 0)
			if is_mod_globals {
				if ld_globals_mods == nil {
					ld_globals_mods = make(map[int]bool)
				}
				ld_globals_mods[cur] = true
			}
		}
	case .Unary:
		ld_scan_expr(nd.a)
	case .Starred:
		ld_scan_expr(nd.a, as_val)
	case .Binary, .Super:
		ld_scan_expr(nd.a)
		ld_scan_expr(nd.b)
	case .Bool_Op:
		cur := max(ld_cur, 0)
		g := ld_main_guard(cur, nd.a)
		ld_scan_expr(nd.a)
		if !((nd.op == .And && g == 1) || (nd.op == .Or && g == 2)) {
			ld_scan_expr(nd.b)
		}
	case .Walrus:
		ld_scan_target(nd.a)
		ld_scan_expr(nd.b)
	case .Subscript:
		if nodes[nd.a].kind == .Attribute && intern_get(nodes[nd.a].b) == "modules" {
			cur := max(ld_cur, 0)
			if nodes[nd.b].kind == .Str_Lit {
				append(&ld_escaped_mod_names, Ld_Esc_Name{mi = cur, name = intern_get(nodes[nd.b].a)})
			} else if nodes[nd.b].kind == .Name && nodes[nd.b].a == u32(Name_Id.Dunder_Name) {
				ld_direct_escaped_mods[cur] = true
			}
		} else if nodes[nd.a].kind == .Attribute && intern_get(nodes[nd.a].b) == "__dict__" && nodes[nd.b].kind == .Str_Lit {
			cur := max(ld_cur, 0)
			ld_attr_refs[nodes[nd.b].a] = true
			if nodes[nodes[nd.a].a].kind == .Name {
				ld_name_attr_refs[Ld_Attr_Key{cur, nodes[nodes[nd.a].a].a, nodes[nd.b].a}] = true
			}
			ld_scan_expr(nodes[nd.a].a, false)
			return
		} else if !ld_shadows_globals && ld_is_globals_call(nd.a) && nodes[nd.b].kind == .Str_Lit {
			cur := max(ld_cur, 0)
			key := nodes[nd.b].a
			ld_refs[key] = true
			ld_mod_refs[ld_ref_key(cur, key)] = true
			ld_val_names[ld_ref_key(cur, key)] = true
			return
		}
		ld_scan_expr(nd.a)
		ld_scan_expr(nd.b)
	case .Compare:
		words := list_get(nd.b)
		if len(words) == 2 && (Op(words[0]) == .In || Op(words[0]) == .Not_In) &&
		   !ld_shadows_globals && ld_is_globals_call(words[1]) {
			cur := max(ld_cur, 0)
			if nodes[nd.a].kind == .Str_Lit {
				ld_mod_refs[ld_ref_key(cur, nodes[nd.a].a)] = true
			}
			ld_scan_expr(nd.a)
			return
		}
		ld_scan_expr(nd.a)
		for i := 1; i < len(words); i += 2 {
			ld_scan_expr(words[i])
		}
	case .If_Exp:
		cur := max(ld_cur, 0)
		switch ld_main_guard(cur, nd.a) {
		case 1:
			ld_scan_expr(nd.c)
		case 2:
			ld_scan_expr(nd.b)
		case:
			ld_scan_expr(nd.a)
			ld_scan_expr(nd.b)
			ld_scan_expr(nd.c)
		}
	case .Slice:
		ld_scan_expr(nd.a)
		ld_scan_expr(nd.b)
		ld_scan_expr(nd.c)
	case .Call:
		cur := max(ld_cur, 0)
		callee := nodes[nd.a]
		args := list_get(nd.b)
		cn := ""
		is_dyn_imp := false
		if callee.kind == .Name {
			cn = intern_get(callee.a)
			is_dyn_imp = cn == "import_module" || cn == "__import__"
		} else if callee.kind == .Attribute {
			cn = intern_get(callee.b)
			is_dyn_imp = cn == "import_module" || cn == "__import__"
		}
		// Statically folded `__import__(__name__)` in `rw_expr` only accesses the enclosing top-level package,
		// never calling runtime `__import__` or exposing unrelated modules.
		if cur > 0 && callee.kind == .Name && cn == "__import__" && nd.c == 0 && len(args) == 1 &&
		   nodes[args[0]].kind == .Name && nodes[args[0]].a == u32(Name_Id.Dunder_Name) &&
		   !ld_modules[cur].defined[callee.a] {
			top := cur
			for ld_modules[top].parent > 0 {
				top = ld_modules[top].parent
			}
			ld_direct_escaped_mods[top] = true
			ld_scan_expr(args[0])
			return
		}
		if callee.kind == .Attribute && !ld_shadows_globals && ld_is_globals_call(callee.a) &&
		   (cn == "get" || cn == "pop" || cn == "setdefault") && nd.c == 0 && len(args) >= 1 &&
		   nodes[args[0]].kind == .Str_Lit {
			key := nodes[args[0]].a
			ld_refs[key] = true
			ld_mod_refs[ld_ref_key(cur, key)] = true
			ld_val_names[ld_ref_key(cur, key)] = true
			for ai in 1 ..< len(args) {
				ld_scan_expr(args[ai])
			}
			return
		}
		if callee.kind == .Attribute && cn == "get" &&
		   nodes[callee.a].kind == .Attribute && intern_get(nodes[callee.a].b) == "modules" &&
		   len(args) >= 1 && nodes[args[0]].kind == .Str_Lit {
			resolved := ld_resolve_esc_mod_name(cur, intern_get(nodes[args[0]].a))
			if resolved != "" {
				append(&ld_escaped_mod_names, Ld_Esc_Name{mi = cur, name = resolved})
			}
		}
		if is_dyn_imp {
			ld_has_dyn_import = true
			if len(args) > 0 && nodes[args[0]].kind == .Str_Lit {
				resolved := ld_resolve_esc_mod_name(cur, intern_get(nodes[args[0]].a))
				if resolved != "" {
					append(&ld_escaped_mod_names, Ld_Esc_Name{mi = cur, name = resolved})
				}
			}
		}
		if callee.kind == .Name {
			switch cn {
			case "getattr", "hasattr", "setattr", "delattr":
				if len(args) >= 2 {
					if nodes[args[1]].kind == .Str_Lit {
						ld_attr_refs[nodes[args[1]].a] = true
					} else if pfx := ld_expr_str_prefix(args[1]); pfx != "" {
						ld_attr_prefixes[pfx] = true
					} else if nodes[args[1]].kind == .Name && (nodes[args[1]].a in ld_const_str_loop) {
						for s_id in ld_const_str_loop[nodes[args[1]].a] {
							ld_attr_refs[s_id] = true
						}
					} else if nodes[args[1]].kind == .Name && (nodes[args[1]].a in ld_var_str_prefixes) {
						for vpfx in ld_var_str_prefixes[nodes[args[1]].a] {
							ld_attr_prefixes[vpfx] = true
						}
					} else if cn == "getattr" || cn == "hasattr" {
						ld_mark_refl_target_mod(cur, args[0])
						if !ld_allows_c_fallback(cur) {
							ld_user_computed_refl = true
							ld_mod_computed_refl[cur] = true
						} else {
							ld_lib_computed_refl = true
							is_mod_recv := nodes[args[0]].kind == .Name && ld_fn_mod_vars[nodes[args[0]].a]
							if ld_in_lib(ld_modules[cur].path) {
								if !is_mod_recv {
									ld_mod_computed_refl[cur] = true
								}
							} else if !ld_is_non_method_site_refl(ld_modules[cur].path) {
								ld_mod_computed_refl[cur] = true
								ld_pkg_computed_refl[ld_top_pkg(ld_modules[cur].name_text)] = true
							}
						}
					}
				}
			case "eval", "exec":
				if !ld_is_safe_lib_eval_path(ld_modules[cur].path) {
					ld_has_unsafe_eval_exec = true
				}
				if !ld_allows_c_fallback(cur) {
					ld_user_eval_exec = true
					if ld_globals_mods == nil {
						ld_globals_mods = make(map[int]bool)
					}
					ld_globals_mods[cur] = true
				}
			}
		}
		if cn == "attrgetter" || cn == "methodcaller" {
			limit := len(args) if cn == "attrgetter" else min(len(args), 1)
			for ai in 0 ..< limit {
				if nodes[args[ai]].kind == .Str_Lit {
					for seg in strings.split(intern_get(nodes[args[ai]].a), ".", context.temp_allocator) {
						if seg != "" {
							ld_attr_refs[intern(seg)] = true
						}
					}
				} else if !ld_allows_c_fallback(cur) {
					ld_user_computed_refl = true
					ld_mod_computed_refl[cur] = true
				} else {
					ld_lib_computed_refl = true
					if ld_in_lib(ld_modules[cur].path) {
						ld_mod_computed_refl[cur] = true
					} else if !ld_is_non_method_site_refl(ld_modules[cur].path) {
						ld_mod_computed_refl[cur] = true
						ld_pkg_computed_refl[ld_top_pkg(ld_modules[cur].name_text)] = true
					}
				}
			}
		}
		if callee.kind == .Attribute && cn == "get" &&
		   nodes[callee.a].kind == .Attribute && intern_get(nodes[callee.a].b) == "__dict__" && len(args) >= 1 {
			if nodes[args[0]].kind == .Str_Lit {
				ld_attr_refs[nodes[args[0]].a] = true
				if nodes[nodes[callee.a].a].kind == .Name {
					ld_name_attr_refs[Ld_Attr_Key{cur, nodes[nodes[callee.a].a].a, nodes[args[0]].a}] = true
				}
				ld_scan_expr(nodes[callee.a].a, false)
				for arg in args { ld_scan_expr(arg) }
				kw := list_get(nd.c)
				for k := 0; k + 1 < len(kw); k += 2 { ld_scan_expr(kw[k + 1]) }
				return
			} else if pfx := ld_expr_str_prefix(args[0]); pfx != "" {
				ld_attr_prefixes[pfx] = true
			} else if nodes[args[0]].kind == .Name && (nodes[args[0]].a in ld_const_str_loop) {
				for s_id in ld_const_str_loop[nodes[args[0]].a] {
					ld_attr_refs[s_id] = true
				}
			} else if nodes[args[0]].kind == .Name && (nodes[args[0]].a in ld_var_str_prefixes) {
				for vpfx in ld_var_str_prefixes[nodes[args[0]].a] {
					ld_attr_prefixes[vpfx] = true
				}
			} else {
				ld_mark_refl_target_mod(cur, nodes[callee.a].a)
				if !ld_allows_c_fallback(cur) {
					ld_user_computed_refl = true
					ld_mod_computed_refl[cur] = true
				} else {
					ld_lib_computed_refl = true
					if ld_in_lib(ld_modules[cur].path) {
						ld_mod_computed_refl[cur] = true
					} else if !ld_is_non_method_site_refl(ld_modules[cur].path) {
						ld_mod_computed_refl[cur] = true
						ld_pkg_computed_refl[ld_top_pkg(ld_modules[cur].name_text)] = true
					}
				}
			}
		}
		// 1-arg `dir(obj)` / `vars(obj)` inspects `obj`, never the enclosing module's globals.
		// `vars(mod)` exposes the module's `__dict__` values, so mark all of its attributes reachable;
		// `dir(mod)` only lists attribute names without invoking functions or reading values.
		is_dir_or_vars_1arg := callee.kind == .Name && (cn == "dir" || cn == "vars") &&
			nd.c == 0 && len(list_get(nd.b)) == 1 && nodes[list_get(nd.b)[0]].kind != .Starred
		if is_dir_or_vars_1arg {
			if cn == "vars" {
				ld_mark_refl_target_mod(cur, args[0])
			}
			ld_scan_expr(nd.a, false)
		} else {
			ld_scan_expr(nd.a)
		}
		for arg in list_get(nd.b) {
			ld_scan_expr(arg)
		}
		kw := list_get(nd.c)
		for k := 0; k + 1 < len(kw); k += 2 {
			ld_scan_expr(kw[k + 1])
		}
	case .List_Display, .Tuple_Display:
		for item in list_get(nd.a) {
			ld_scan_expr(item, as_val)
		}
	case .Set_Display:
		for item in list_get(nd.a) {
			ld_scan_expr(item)
		}
	case .Dict_Display:
		words := list_get(nd.a)
		for i := 0; i + 1 < len(words); i += 2 {
			ld_scan_expr(words[i])
			ld_scan_expr(words[i + 1])
		}
	case .Attribute:
		cur := max(ld_cur, 0)
		if nd.b == intern("__subclasses__") {
			if !(ld_in_lib(ld_modules[cur].path) && ld_modules[cur].name_text == "functools") {
				ld_has_subclasses_refl = true
			}
		}
		if nd.b == intern("__dict__") {
			ld_mark_refl_target_mod(cur, nd.a)
		}
		if nodes[nd.a].kind == .Name {
			base := nodes[nd.a].a
			ld_refs[nd.b] = true
			ld_attr_refs[nd.b] = true
			ld_name_attr_refs[Ld_Attr_Key{cur, base, nd.b}] = true
			if as_val {
				ld_name_attr_vals[Ld_Attr_Key{cur, base, nd.b}] = true
			}
			ld_scan_expr(nd.a, false)
		} else {
			rev := make([dynamic]u32, 0, 4, context.temp_allocator)
			cur_n := n
			for nodes[cur_n].kind == .Attribute {
				seg := nodes[cur_n].b
				ld_refs[seg] = true
				ld_attr_refs[seg] = true
				append(&rev, seg)
				cur_n = nodes[cur_n].a
			}
			if nodes[cur_n].kind == .Name {
				base := nodes[cur_n].a
				segs := make([dynamic]u32, len(rev))
				for i := 0; i < len(rev); i += 1 {
					segs[i] = rev[len(rev) - 1 - i]
				}
				ld_name_attr_refs[Ld_Attr_Key{cur, base, segs[0]}] = true
				append(&ld_attr_chains, Ld_Attr_Chain{mi = cur, base = base, segs = segs, as_val = as_val})
				ld_scan_expr(cur_n, false)
			} else {
				ld_scan_expr(cur_n, true)
			}
		}
	case .List_Comp, .Gen_Exp:
		for cl in list_get(nd.b) {
			cf := nodes[cl]
			// Record constant prefixes from `[... for x in dir(obj) if x.startswith("pfx")]`.
			if nodes[cf.a].kind == .Name && nodes[cf.b].kind == .Call &&
			   nodes[nodes[cf.b].a].kind == .Name && intern_get(nodes[nodes[cf.b].a].a) == "dir" {
				lvar := nodes[cf.a].a
				for cond in list_get(cf.c) {
					cn := nodes[cond]
					if cn.kind == .Call && nodes[cn.a].kind == .Attribute &&
					   nodes[nodes[cn.a].a].kind == .Name && nodes[nodes[cn.a].a].a == lvar &&
					   intern_get(nodes[cn.a].b) == "startswith" {
						sargs := list_get(cn.b)
						if len(sargs) >= 1 {
							sa := nodes[sargs[0]]
							if sa.kind == .Str_Lit && intern_get(sa.a) != "" {
								ld_attr_prefixes[intern_get(sa.a)] = true
							} else if sa.kind == .Tuple_Display {
								for it in list_get(sa.a) {
									if nodes[it].kind == .Str_Lit && intern_get(nodes[it].a) != "" {
										ld_attr_prefixes[intern_get(nodes[it].a)] = true
									}
								}
							}
						}
					}
				}
			}
			ld_scan_target(cf.a)
			ld_scan_expr(cf.b)
			for cond in list_get(cf.c) {
				ld_scan_expr(cond)
			}
		}
		ld_scan_expr(nd.a)
	case .Lambda:
		ld_scan_params(nd.a)
		ld_scan_expr(nd.b)
	case .Param_Default:
		ld_scan_expr(nd.a)
		ld_scan_expr(nd.b)
	case:
		ld_all_reachable = true
	}
}

// A CPython Lib module registers one of its imports under a dotted name: os.py's `sys.modules['os.path'] = path` (path is posixpath), so that
// the `from os.path import ...` after it, and every `import os.path`, find that module. The statement is decided here and becomes `pass`.
ld_register_module_alias :: proc(ctx: Ld_Ctx, s: u32) -> bool {
	nd := nodes[s]
	if ctx.func != 0 || len(list_get(nd.c)) != 0 || !ld_in_lib(ld_modules[ctx.mi].path) {
		return false
	}
	target, value := nodes[nd.a], nodes[nd.b]
	if target.kind != .Subscript || value.kind != .Name {
		return false
	}
	key_id: u32
	if nodes[target.b].kind == .Str_Lit {
		key_id = nodes[target.b].a
	} else if nodes[target.b].kind == .Name && nodes[target.b].a == u32(Name_Id.Dunder_Name) {
		key_id = ld_modules[ctx.mi].name
	} else {
		return false
	}
	obj := nodes[target.a]
	if obj.kind != .Attribute || intern_get(obj.b) != "modules" || nodes[obj.a].kind != .Name {
		return false
	}
	is_sys := intern_get(nodes[obj.a].a) == "sys"
	if !is_sys {
		for st in ld_modules[ctx.mi].sites {
			if site, known := ld_sites[st]; known {
				for b in site.binds {
					if b.kind == .Native && intern_get(b.native) == "sys" && b.name == nodes[obj.a].a {
						is_sys = true
					}
				}
			}
		}
	}
	if !is_sys {
		return false
	}
	found := -1
	for st in ld_modules[ctx.mi].sites {
		if site, known := ld_sites[st]; known {
			for b in site.binds {
				if b.kind == .Alias && b.name == value.a {
					found = b.target
				}
			}
		}
	}
	if found < 0 {
		return false
	}
	ld_by_name[key_id] = found
	if key_id == ld_modules[ctx.mi].name && found != ctx.mi {
		ld_modules[ctx.mi].replaced_by = found
	}
	nodes[s] = Node{kind = .Pass, pos = nd.pos}
	return true
}

ld_scan_stmts :: proc(ctx: Ld_Ctx, ref: u32) {
	for s in list_get(ref) {
		ld_scan_stmt(ctx, s)
		if ld_guarded_abort || (ctx.func == 0 && ld_stmt_terminates(ctx.mi, s)) {
			return
		}
	}
}

// Returns true if `e` is a side-effect-free container/literal expression whose only Name
// references are earlier top-level `def` functions of module `mi` (cannot raise at import time).
ld_is_pure_container_expr :: proc(mi: int, e: u32, pos: u32) -> bool {
	if e == 0 {
		return false
	}
	nd := nodes[e]
	#partial switch nd.kind {
	case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit:
		return true
	case .Name:
		// Only allow earlier top-level `def` in the same module (guaranteed bound before `pos`).
		for f in ld_funcs {
			if f.mi == mi && f.cls == 0 && f.name == nd.a && nodes[f.node].pos < pos {
				return true
			}
		}
		if cls_pos, ok := ld_cls_def_pos[ld_ref_key(mi, nd.a)]; ok && cls_pos < pos {
			return true
		}
		return false
	case .Tuple_Display, .List_Display:
		for item in list_get(nd.a) {
			if !ld_is_pure_container_expr(mi, item, pos) {
				return false
			}
		}
		return true
	case .Dict_Display:
		items := list_get(nd.a)
		for i := 0; i + 1 < len(items); i += 2 {
			kn := nodes[items[i]]
			if kn.kind != .Str_Lit && kn.kind != .Int_Lit && kn.kind != .Bool_Lit && kn.kind != .None_Lit {
				return false
			}
			if !ld_is_pure_container_expr(mi, items[i + 1], pos) {
				return false
			}
		}
		return true
	}
	return false
}

ld_is_pure_dict_key :: proc(e: u32) -> bool {
	if e == 0 {
		return false
	}
	k := nodes[e].kind
	return k == .Str_Lit || k == .Int_Lit || k == .Bool_Lit || k == .None_Lit
}

ld_scan_stmt :: proc(ctx: Ld_Ctx, s: u32) {
	nd := nodes[s]
	inner := ctx
	inner.depth += 1
	#partial switch nd.kind {
	case .Pass, .Break, .Continue:
		return
	case .Import, .Import_From:
		// PEP 810 `lazy import`: defer parsing & loading until a bound name is actually referenced
		// (or the enclosing module escapes / calls globals()).
		if ctx.func == 0 && !ctx.guarded && .Lazy in nd.flags &&
		   (nd.kind == .Import || (nd.kind == .Import_From && nd.d == 0)) {
			bnames := make([dynamic]u32, 0, 4)
			if nd.kind == .Import {
				words := list_get(nd.a)
				for i := 0; i + 1 < len(words); i += 2 {
					bound := words[i + 1]
					if bound == 0 {
						text := intern_get(words[i])
						if dot := strings.index_byte(text, '.'); dot >= 0 {
							text = text[:dot]
						}
						bound = intern(text)
					}
					append(&bnames, bound)
				}
			} else {
				names := list_get(nd.c)
				for i := 0; i + 1 < len(names); i += 2 {
					bound := names[i + 1] if names[i + 1] != 0 else names[i]
					append(&bnames, bound)
				}
			}
			append(&ld_deferred_lazy, Ld_Lazy_Site{ctx = ctx, stmt = s, names = bnames})
			return
		}
		ld_resolve_site(ctx, s)
	case .Expr_Stmt, .Return:
		if nd.kind == .Expr_Stmt && ld_globals_helper_call(ctx, s) {
			return
		}
		if ctx.func == 0 && nd.kind == .Expr_Stmt && nodes[nd.a].kind == .Call &&
		   nodes[nodes[nd.a].a].kind == .Name && rtc_body_name(nodes[nodes[nd.a].a].a) {
			ld_register_cbody_deferrable(ctx.mi, nodes[nodes[nd.a].a].a, nd.pos)
		}
		// Defer pure top-level table registrations like `copyreg.pickle(type(int | str), pickle_union)`:
		// registering a known local `def` into a single-assigned dict never invokes the function body
		// until the dict itself is read.
		if ctx.func == 0 && ctx.mi > 0 && nd.kind == .Expr_Stmt && nodes[nd.a].kind == .Call &&
		   nodes[nd.a].c == 0 && nodes[nodes[nd.a].a].kind == .Name && !ld_globals_mods[ctx.mi] &&
		   !ld_modules[ctx.mi].self_replaced {
			call_args := list_get(nodes[nd.a].b)
			if dname, vidx, is_reg := ld_is_pure_table_registrar(ctx.mi, nodes[nodes[nd.a].a].a); is_reg && vidx < len(call_args) {
				varg := call_args[vidx]
				if nodes[varg].kind == .Name {
					is_earlier_def := false
					for f in ld_funcs {
						if f.mi == ctx.mi && f.cls == 0 && f.name == nodes[varg].a &&
						   nodes[f.node].pos < nd.pos && !(.Decorated in nodes[f.node].flags) {
							is_earlier_def = true
							break
						}
					}
					if is_earlier_def {
						ld_scan_expr(nodes[nd.a].a)
						for ai := 0; ai < len(call_args); ai += 1 {
							if ai != vidx {
								ld_scan_expr(call_args[ai])
							}
						}
						append(&ld_deferred_globals, Ld_Def_Global{mi = ctx.mi, name = dname, expr = varg})
						return
					}
				}
			}
		}
		ld_scan_expr(nd.a)
	case .Assign:
		if ctx.func != 0 && nd.c == 0 && nodes[nd.a].kind == .Name {
			if ld_is_sys_modules_lookup(nd.b) {
				ld_fn_mod_vars[nodes[nd.a].a] = true
			} else if nodes[nd.a].a in ld_fn_mod_vars {
				delete_key(&ld_fn_mod_vars, nodes[nd.a].a)
			}
		}
		if ld_globals_alias_assign(ctx, s) {
			return
		}
		if ld_register_module_alias(ctx, s) {
			return
		}
		if ctx.func == 0 && len(list_get(nd.c)) == 0 && nodes[nd.a].kind == .Name &&
		   ld_is_globals_call(nd.b) && ld_is_writeonly_globals_alias(ctx.mi, nodes[nd.a].a, s) {
			return
		}
		if ctx.func == 0 && len(list_get(nd.c)) == 0 && nodes[nd.a].kind == .Subscript {
			sub := nodes[nd.a]
			obj := nodes[sub.a]
			if obj.kind == .Attribute && intern_get(obj.b) == "modules" && nodes[obj.a].kind == .Name {
				is_sys := intern_get(nodes[obj.a].a) == "sys"
				if !is_sys {
					for st in ld_modules[ctx.mi].sites {
						if site, known := ld_sites[st]; known {
							for b in site.binds {
								if b.kind == .Native && intern_get(b.native) == "sys" && b.name == nodes[obj.a].a {
									is_sys = true
								}
							}
						}
					}
				}
				if is_sys {
					key_matches := false
					if nodes[sub.b].kind == .Name && nodes[sub.b].a == u32(Name_Id.Dunder_Name) {
						key_matches = true
					} else if nodes[sub.b].kind == .Str_Lit && intern_get(nodes[sub.b].a) == ld_shown_name(ctx.mi) {
						key_matches = true
					}
					if key_matches {
						ld_modules[ctx.mi].self_replaced = true
						if ld_globals_mods == nil {
							ld_globals_mods = make(map[int]bool)
						}
						ld_globals_mods[ctx.mi] = true
					}
				}
			}
		}
		if nodes[nd.a].kind == .Name && ctx.func == 0 && intern_get(nodes[nd.a].a) == "__all__" {
			ld_in_all_assign = true
		}
		// Static-class hoisted @classmethod/@staticmethod/@property:
		// `Cls.meth = (classmethod|staticmethod|property)(__canopy_decoN_meth)`
		if ctx.func == 0 && nd.c == 0 && nodes[nd.a].kind == .Attribute && nodes[nd.b].kind == .Call && nodes[nd.b].c == 0 {
			rhs_c := nodes[nd.b]
			rargs := list_get(rhs_c.b)
			if len(rargs) == 1 && nodes[rhs_c.a].kind == .Name && nodes[rargs[0]].kind == .Name &&
			   strings.has_prefix(intern_get(nodes[rargs[0]].a), "__canopy_deco") {
				ct := intern_get(nodes[rhs_c.a].a)
				if (ct == "classmethod" || ct == "staticmethod" || ct == "property") && !ld_modules[ctx.mi].defined[nodes[rhs_c.a].a] {
					if nodes[nd.a].a != 0 && nodes[nodes[nd.a].a].kind == .Name {
						cls_nm := nodes[nodes[nd.a].a].a
						ld_rt_meth_cls[ld_ref_key(ctx.mi, nodes[rargs[0]].a)] = cls_nm
						if !ld_cls_deferrable[ld_ref_key(ctx.mi, cls_nm)] {
							ld_scan_expr(nodes[nd.a].a, false)
						}
					} else {
						ld_scan_expr(nodes[nd.a].a, false)
					}
					ld_rt_meth_name[ld_ref_key(ctx.mi, nodes[rargs[0]].a)] = nodes[nd.a].b
					return
				}
			}
		}
		// Conditional module-level PEP 562 `__getattr__ = __canopy_closure(__canopy_cdefN___getattr__, env, dflt, qual)`
		if ctx.func == 0 && nd.c == 0 && nodes[nd.a].kind == .Name && intern_get(nodes[nd.a].a) == "__getattr__" &&
		   nodes[nd.b].kind == .Call && nodes[nodes[nd.b].a].kind == .Name &&
		   intern_get(nodes[nodes[nd.b].a].a) == "__canopy_closure" {
			cargs := list_get(nodes[nd.b].b)
			if len(cargs) == 4 && nodes[cargs[0]].kind == .Name {
				ld_scan_expr(cargs[1])
				ld_scan_expr(cargs[2])
				ld_scan_expr(cargs[3])
				ld_mod_getattr_fn[ld_ref_key(ctx.mi, nodes[cargs[0]].a)] = true
				return
			}
		}
		// Defer pure module-level container globals (e.g. `shutil._ARCHIVE_FORMATS = {'tar': (_make_tarball, ...)}`)
		// and their constant-key subscript updates until the global is referenced.
		if ctx.func == 0 && ctx.mi > 0 && nd.c == 0 && !ld_globals_mods[ctx.mi] && !ld_modules[ctx.mi].self_replaced {
			if nodes[nd.a].kind == .Name && strings.has_prefix(intern_get(nodes[nd.a].a), "__canopy_bases") &&
			   nodes[nd.b].kind == .Tuple_Display &&
			   ld_try_defer_rt_bases(ctx.mi, nodes[nd.a].a, nd.b, nd.pos) {
				return
			}
			if nodes[nd.a].kind == .Name && intern_get(nodes[nd.a].a) != "__all__" && !ck_is_dunder(nodes[nd.a].a) {
				rhs_k := nodes[nd.b].kind
				if (rhs_k == .Dict_Display || rhs_k == .List_Display || rhs_k == .Tuple_Display || rhs_k == .Name) &&
				   ld_is_pure_container_expr(ctx.mi, nd.b, nd.pos) {
					gname := nodes[nd.a].a
					append(&ld_deferred_globals, Ld_Def_Global{mi = ctx.mi, name = gname, expr = nd.b})
					ld_deferred_global_set[ld_ref_key(ctx.mi, gname)] = true
					if rhs_k == .Dict_Display && ld_name_single_assign_in_mod(ctx.mi, gname, s) {
						ld_pure_dict_globals[ld_ref_key(ctx.mi, gname)] = true
					}
					return
				}
			} else if nodes[nd.a].kind == .Subscript && nodes[nodes[nd.a].a].kind == .Name {
				gname := nodes[nodes[nd.a].a].a
				if ld_deferred_global_set[ld_ref_key(ctx.mi, gname)] &&
				   ld_is_pure_dict_key(nodes[nd.a].b) &&
				   ld_is_pure_container_expr(ctx.mi, nd.b, nd.pos) {
					append(&ld_deferred_globals, Ld_Def_Global{mi = ctx.mi, name = gname, expr = nd.b})
					return
				}
			} else if nodes[nd.a].kind == .Attribute && nodes[nodes[nd.a].a].kind == .Name &&
			          ld_is_pure_container_expr(ctx.mi, nd.b, nd.pos) {
				// Pure attribute store onto an earlier top-level `def` (e.g. `_make_tarball.supports_root_dir = True`)
				// never calls the function body; defer scanning its RHS until the function is referenced.
				fname := nodes[nodes[nd.a].a].a
				if ld_is_pure_container_expr(ctx.mi, nodes[nd.a].a, nd.pos) {
					append(&ld_deferred_globals, Ld_Def_Global{mi = ctx.mi, name = fname, expr = nd.b})
					return
				}
			}
		}
		ld_scan_target(nd.a)
		ld_scan_expr(nd.b)
		ld_in_all_assign = false
		for t in list_get(nd.c) {
			ld_scan_target(t)
		}
	case .Ann_Assign:
		ld_scan_target(nd.a)
		ld_scan_expr(nd.b)
		ld_scan_expr(nd.c)
	case .Aug_Assign, .Assert, .Raise:
		ld_scan_expr(nd.a)
		ld_scan_expr(nd.b)
	case .Del:
		if ld_globals_helper_del(ctx, s) {
			return
		}
		for t in list_get(nd.a) {
			ld_scan_target(t)
		}
	case .If:
		switch ld_main_guard(ctx.mi, nd.a) {
		case 1:
			ld_scan_stmts(ctx, nd.c)
		case 2:
			ld_scan_stmts(ctx, nd.b)
		case:
			ld_scan_expr(nd.a)
			pfx_var, pfxs := ld_extract_if_str_prefixes(nd.a)
			had_prev_pfx := false
			prev_pfxs: []string
			if pfx_var != 0 && len(pfxs) > 0 && !ld_block_binds_name(nd.b, pfx_var) {
				prev_pfxs, had_prev_pfx = ld_var_str_prefixes[pfx_var]
				ld_var_str_prefixes[pfx_var] = pfxs
			} else {
				pfx_var = 0
			}
			ld_scan_stmts(inner, nd.b)
			if pfx_var != 0 {
				if had_prev_pfx {
					ld_var_str_prefixes[pfx_var] = prev_pfxs
				} else {
					delete_key(&ld_var_str_prefixes, pfx_var)
				}
			}
			ld_scan_stmts(inner, nd.c)
		}
	case .While:
		ld_scan_expr(nd.a)
		ld_scan_stmts(inner, nd.b)
	case .For:
		ld_scan_target(nd.a)
		ld_scan_expr(nd.b)
		loop_var: u32 = 0
		had_prev := false
		prev_strs: []u32
		if nodes[nd.a].kind == .Name {
			bn := nodes[nd.b]
			if bn.kind == .List_Display || bn.kind == .Tuple_Display || bn.kind == .Set_Display {
				items := list_get(bn.a)
				if len(items) > 0 {
					all_str := true
					for it in items {
						if nodes[it].kind != .Str_Lit {
							all_str = false
							break
						}
					}
					if all_str {
						loop_var = nodes[nd.a].a
						prev_strs, had_prev = ld_const_str_loop[loop_var]
						strs := make([]u32, len(items), context.temp_allocator)
						for it, ki in items {
							strs[ki] = nodes[it].a
						}
						ld_const_str_loop[loop_var] = strs
					}
				}
			}
		}
		ld_scan_stmts(inner, nd.c)
		if loop_var != 0 {
			if had_prev {
				ld_const_str_loop[loop_var] = prev_strs
			} else {
				delete_key(&ld_const_str_loop, loop_var)
			}
		}
	case .Try:
		body_ctx := inner
		if ld_catches_import_error(nd) {
			body_ctx.guarded = true
		}
		if body_ctx.guarded {
			try_stmts := list_get(nd.a)
			cut := len(try_stmts)
			for ts, ti in try_stmts {
				ld_scan_stmt(body_ctx, ts)
				if ld_guarded_abort {
					return
				}
				if ld_stmt_terminates(ctx.mi, ts) {
					cut = ti + 1
					break
				}
				if nodes[ts].kind == .Import || nodes[ts].kind == .Import_From {
					if site, known := ld_sites[ts]; known && site.err_class != "" && !site.lazy_deferred && (ld_allows_c_fallback(ctx.mi) || site.ext_missing > 0) {
						cut = ti + 1
						break
					}
				}
			}
			if cut < len(try_stmts) {
				nodes[s].a = list_add(try_stmts[:cut])
			}
		} else {
			ld_scan_stmts(body_ctx, nd.a)
			if ld_guarded_abort {
				return
			}
		}
		if ld_in_lib(ld_modules[ctx.mi].path) && ld_body_cannot_fail_at_import(nd.a) {
			// CPython never runs these handlers: they become a bare `raise`, which ends them, so that the names the try body binds are
			// definitely assigned after the statement and a name the handler binds (abc.py's `ABCMeta`) is not needed
			for h in list_get(nd.b) {
				nodes[h].c = list_add([]u32{node_add(Node{kind = .Raise, pos = nodes[h].pos})})
			}
		}
		if ld_guarded_depth > 0 && ctx.func == 0 && !ctx.guarded && body_ctx.guarded && ld_body_raises_at_import(nd.a) && ld_import_handler_reraises(nd) {
			body_ext := ld_body_ext_missing(nd.a)
			if ld_guarded_allow_c || body_ext >= 0 {
				ld_guarded_abort = true
				if body_ext >= 0 {
					ld_guarded_missing_ext = body_ext
				}
				return
			}
		}
		for h in list_get(nd.b) {
			ld_scan_expr(nodes[h].a)
			ld_scan_stmts(inner, nodes[h].c)
			if ld_guarded_abort {
				return
			}
		}
		if ld_body_raises_at_import(nd.a) || ld_stmts_terminate(ctx.mi, nd.a) {
			// the body always raises at an import that failed at compile time, so CPython never runs the `else:` clause (an import in it is dead code,
			// and it may read the name that the import would have bound: `else: nonexistent = _nonexistent_c_mod`): the clause is dropped
			nodes[s].c = 0
		} else {
			ld_scan_stmts(inner, nd.c)
			if ld_guarded_abort {
				return
			}
		}
		ld_scan_stmts(inner, nd.d)
	case .Func_Def:
		ld_scan_params(nd.b)
		ld_scan_expr(nd.d)
		if ctx.func != 0 {
			saved_depth, saved_sh := ld_func_depth, ld_shadows_globals
			ld_func_depth += 1
			ld_shadows_globals = ld_shadows_globals || ld_func_binds_globals(s)
			ld_scan_stmts(inner, nd.c)
			ld_func_depth, ld_shadows_globals = saved_depth, saved_sh
		} else {
			ld_func_index[s] = len(ld_funcs)
			append(&ld_funcs, Ld_Func{node = s, name = nd.a, cls = ctx.cls, mi = ctx.mi, top = ctx.top})
			if ld_has_import(nd.c) {
				ld_needs_rewrite = true
			}
		}
	case .Class_Def:
		bases_deferred := false
		if ctx.func == 0 && !(.Decorated in nd.flags) && ld_modules[ctx.mi].name_text != "codecs" {
			all_pure_bases := true
			for b in list_get(nd.e) {
				if !ld_is_pure_base_expr(ctx.mi, b) {
					all_pure_bases = false
					break
				}
			}
			if all_pure_bases {
				ck := ld_ref_key(ctx.mi, nd.a)
				ld_cls_deferrable[ck] = true
				ld_cls_def_pos[ck] = nd.pos
				if ld_classdef_defines_init_subclass(nd.b) {
					ld_cls_has_init_subclass[ck] = true
				}
				if ctx.mi > 0 && !ld_globals_mods[ctx.mi] && !ld_modules[ctx.mi].self_replaced {
					for b in list_get(nd.e) {
						append(&ld_deferred_globals, Ld_Def_Global{mi = ctx.mi, name = nd.a, expr = b})
					}
					bases_deferred = true
				}
			}
		}
		if !bases_deferred {
			for b in list_get(nd.e) {
				ld_scan_expr(b)
			}
		}
		class_ctx := inner
		class_ctx.cls = nd.a
		ld_scan_stmts(class_ctx, nd.b)
	case:
		ld_all_reachable = true
	}
}

// ---------------------------------------------------------------------------
// Import sites: what each import statement loads and binds
// ---------------------------------------------------------------------------

ld_site_fail :: proc(site: ^Ld_Site, cls: string, text: string) {
	if site.err_class == "" {
		site.err_class = cls
		site.err_text = text
	}
}

ld_site_error :: proc(stmt: u32, cls: string, text: string) {
	if site, known := ld_sites[stmt]; known {
		ld_site_fail(site, cls, text)
	}
}

// Is `text` (without dots) one of the modules the checker knows natively? A regular file or package in script dir, --path, or PYTHONPATH wins over math.
ld_native_text :: proc(text: string) -> bool {
	if text == "sys" {
		return true
	}
	return (text == "math" || native_module_known(text)) && ld_find_before_lib(text).kind == .None
}

ld_typing_loaded: bool

ld_typing_used_expr :: proc(n: u32, u_id, o_id: u32) -> bool {
	if n == 0 {
		return false
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Name:
		return nd.a == u_id || nd.a == o_id
	case .Unary, .Starred, .Attribute:
		return ld_typing_used_expr(nd.a, u_id, o_id)
	case .Binary, .Bool_Op, .Subscript, .Super, .Walrus, .Param_Default:
		return ld_typing_used_expr(nd.a, u_id, o_id) || ld_typing_used_expr(nd.b, u_id, o_id)
	case .Compare:
		if ld_typing_used_expr(nd.a, u_id, o_id) {
			return true
		}
		words := list_get(nd.b)
		for i := 1; i < len(words); i += 2 {
			if ld_typing_used_expr(words[i], u_id, o_id) {
				return true
			}
		}
	case .If_Exp, .Slice:
		return ld_typing_used_expr(nd.a, u_id, o_id) || ld_typing_used_expr(nd.b, u_id, o_id) || ld_typing_used_expr(nd.c, u_id, o_id)
	case .Call:
		if ld_typing_used_expr(nd.a, u_id, o_id) {
			return true
		}
		for arg in list_get(nd.b) {
			if ld_typing_used_expr(arg, u_id, o_id) {
				return true
			}
		}
		kw := list_get(nd.c)
		for k := 0; k + 1 < len(kw); k += 2 {
			if ld_typing_used_expr(kw[k + 1], u_id, o_id) {
				return true
			}
		}
	case .List_Display, .Tuple_Display, .Set_Display, .Dict_Display:
		for item in list_get(nd.a) {
			if ld_typing_used_expr(item, u_id, o_id) {
				return true
			}
		}
	case .List_Comp, .Gen_Exp:
		if ld_typing_used_expr(nd.a, u_id, o_id) {
			return true
		}
		for cl in list_get(nd.b) {
			cf := nodes[cl]
			if ld_typing_used_expr(cf.a, u_id, o_id) || ld_typing_used_expr(cf.b, u_id, o_id) {
				return true
			}
			for cond in list_get(cf.c) {
				if ld_typing_used_expr(cond, u_id, o_id) {
					return true
				}
			}
		}
	case .Lambda:
		params := list_get(nd.a)
		for k := 0; k + 2 < len(params); k += 3 {
			_, dflt := param_split(params[k + 1])
			if ld_typing_used_expr(dflt, u_id, o_id) {
				return true
			}
		}
		return ld_typing_used_expr(nd.b, u_id, o_id)
	}
	return false
}

ld_typing_used_block :: proc(ref: u32, u_id, o_id, typing_id: u32) -> bool {
	for s in list_get(ref) {
		nd := nodes[s]
		#partial switch nd.kind {
		case .Import:
			words := list_get(nd.a)
			for i := 0; i + 1 < len(words); i += 2 {
				if words[i] == typing_id {
					return true
				}
			}
		case .Import_From:
			if nd.b == 0 && nd.a == typing_id {
				if nd.d == 1 {
					return true
				}
				names := list_get(nd.c)
				for i := 0; i + 1 < len(names); i += 2 {
					if (names[i] != u_id && names[i] != o_id) || names[i + 1] != 0 {
						return true
					}
				}
			}
		case .Expr_Stmt, .Return:
			if ld_typing_used_expr(nd.a, u_id, o_id) {
				return true
			}
		case .Assign:
			if ld_typing_used_expr(nd.a, u_id, o_id) || ld_typing_used_expr(nd.b, u_id, o_id) {
				return true
			}
			for t in list_get(nd.c) {
				if ld_typing_used_expr(t, u_id, o_id) {
					return true
				}
			}
		case .Ann_Assign:
			// Skip nd.b (annotation); check target and value only.
			if ld_typing_used_expr(nd.a, u_id, o_id) || ld_typing_used_expr(nd.c, u_id, o_id) {
				return true
			}
		case .Aug_Assign, .Assert, .Raise:
			if ld_typing_used_expr(nd.a, u_id, o_id) || ld_typing_used_expr(nd.b, u_id, o_id) {
				return true
			}
		case .Del:
			for t in list_get(nd.a) {
				if ld_typing_used_expr(t, u_id, o_id) {
					return true
				}
			}
		case .If:
			if ld_typing_used_expr(nd.a, u_id, o_id) || ld_typing_used_block(nd.b, u_id, o_id, typing_id) || ld_typing_used_block(nd.c, u_id, o_id, typing_id) {
				return true
			}
		case .While:
			if ld_typing_used_expr(nd.a, u_id, o_id) || ld_typing_used_block(nd.b, u_id, o_id, typing_id) {
				return true
			}
		case .For:
			if ld_typing_used_expr(nd.a, u_id, o_id) || ld_typing_used_expr(nd.b, u_id, o_id) || ld_typing_used_block(nd.c, u_id, o_id, typing_id) {
				return true
			}
		case .Try:
			if ld_typing_used_block(nd.a, u_id, o_id, typing_id) || ld_typing_used_block(nd.c, u_id, o_id, typing_id) || ld_typing_used_block(nd.d, u_id, o_id, typing_id) {
				return true
			}
			for h in list_get(nd.b) {
				if ld_typing_used_expr(nodes[h].a, u_id, o_id) || ld_typing_used_block(nodes[h].c, u_id, o_id, typing_id) {
					return true
				}
			}
		case .Func_Def:
			// Skip parameter annotations and return annotation; check defaults and body.
			params := list_get(nd.b)
			for k := 0; k + 2 < len(params); k += 3 {
				_, dflt := param_split(params[k + 1])
				if ld_typing_used_expr(dflt, u_id, o_id) {
					return true
				}
			}
			if ld_typing_used_block(nd.c, u_id, o_id, typing_id) {
				return true
			}
		case .Class_Def:
			for b in list_get(nd.b) {
				if ld_typing_used_expr(b, u_id, o_id) {
					return true
				}
			}
			if ld_typing_used_block(nd.c, u_id, o_id, typing_id) {
				return true
			}
		}
	}
	return false
}

// True when `from typing import Union/Optional` is purely for compile-time annotations (zero runtime typing cost).
ld_is_static_typing_from :: proc(ctx: Ld_Ctx, stmt: u32, site: ^Ld_Site) -> bool {
	if ctx.func != 0 || !site.direct || ld_in_lib(ld_modules[ctx.mi].path) || ld_typing_loaded {
		return false
	}
	nd := nodes[stmt]
	if nd.b != 0 || nd.d != 0 {
		return false
	}
	u_id := intern("Union")
	o_id := intern("Optional")
	typing_id := intern("typing")
	names := list_get(nd.c)
	if len(names) == 0 {
		return false
	}
	for i := 0; i + 1 < len(names); i += 2 {
		if (names[i] != u_id && names[i] != o_id) || names[i + 1] != 0 {
			return false
		}
	}
	return !ld_typing_used_block(nodes[ld_modules[ctx.mi].root].a, u_id, o_id, typing_id)
}

// Load every module on the path a.b.c; each is appended to site.chain. Returns the last, or -1 with the site's error set.
ld_resolve_path :: proc(ctx: Ld_Ctx, stmt: u32, site: ^Ld_Site, text: string) -> int {
	parts := strings.split(text, ".")
	cur := -1
	prefix := ""
	for part, k in parts {
		prefix = part if k == 0 else strings.concatenate({prefix, ".", part})
		id := intern(prefix)
		if known, found := ld_by_name[id]; found && known != 0 {
			cur = known
			append(&site.chain, cur)
			continue
		}
		found_file: Ld_Found
		if k == 0 {
			found_file = ld_find_top(part)
		} else {
			if !ld_modules[cur].is_package && !(ld_mod_is_ext(cur) && part == "lib") {
				ld_site_fail(site, "ModuleNotFoundError", fmt.aprintf("No module named '%s'; '%s' is not a package", prefix, ld_modules[cur].name_text))
				return -1
			}
			found_file = ld_find_sub(cur, part)
		}
		if found_file.kind == .Extension {
			if ctx.guarded && ld_allows_c_fallback(ctx.mi) {
				ld_site_fail(site, "ModuleNotFoundError", fmt.aprintf("No module named '%s'", prefix))
				return -1
			}
			if ctx.func != 0 && ld_allows_c_fallback(ctx.mi) {
				ld_lib_note(ld_modules[ctx.mi].path, prefix)
				ld_site_fail(site, "ImportError", fmt.aprintf("'%s' is a C extension module and canopy compiles pure Python only", prefix))
				return -1
			}
			if ld_guarded_depth > 0 && ld_guarded_allow_c {
				ld_guarded_abort = true
				return -1
			}
			fatal(nodes[stmt].pos, "import of '%s' is not supported: '%s' is a C extension module (%s) and canopy compiles pure Python only; pass --pybridge to load C extensions via libpython (in a third-party module, an import inside try/except ImportError runs the except branch instead)", prefix, prefix, found_file.path)
		}
		if found_file.kind == .None {
			if k == 0 && ld_is_c_module(part) && !(ctx.guarded && ld_allows_c_fallback(ctx.mi)) {
				if ctx.func != 0 && ld_allows_c_fallback(ctx.mi) {
					ld_lib_note(ld_modules[ctx.mi].path, part)
					ld_site_fail(site, "ImportError", fmt.aprintf("canopy has no native core for C module '%s'", part))
					return -1
				}
				if ld_guarded_depth > 0 && ld_guarded_allow_c {
					ld_guarded_abort = true
					return -1
				}
				fatal(nodes[stmt].pos, "import of '%s' is not supported: it is a C module in CPython and canopy has no native core for it; pass --pybridge to load C modules via libpython (in a CPython Lib or third-party module, an import inside try/except ImportError runs the except branch instead)", part)
			}
			ld_site_fail(site, "ModuleNotFoundError", fmt.aprintf("No module named '%s'", prefix))
			return -1
		}
		if (ctx.func != 0 || .Lazy in nodes[stmt].flags) && (ld_in_lib(found_file.path) || found_file.third_party) && ld_allows_c_fallback(ctx.mi) {
			for lazy in LD_LAZY_UNCOMPILABLE {
				if (k == 0 && lazy == part) || lazy == prefix {
					progress_clear()
					ld_lib_note(ld_modules[ctx.mi].path, prefix)
					if ctx.func == 0 && .Lazy in nodes[stmt].flags {
						site.lazy_deferred = true
					}
					if found_file.third_party {
						ld_site_fail(site, "ImportError", fmt.aprintf("canopy cannot compile '%s' yet (%s)", prefix, found_file.path))
					} else {
						ld_site_fail(site, "ImportError", fmt.aprintf("canopy cannot compile Lib/%s.py yet", prefix))
					}
					return -1
				}
			}
		}
		if k == 0 && ctx.guarded && ld_in_lib(found_file.path) && ld_allows_c_fallback(ctx.mi) {
			for wrap in LD_GUARDED_C_WRAPPERS {
				if wrap == part {
					ld_site_fail(site, "ModuleNotFoundError", fmt.aprintf("No module named '%s'", prefix))
					return -1
				}
			}
		}
		if k == 0 && ld_in_lib(found_file.path) {
			for blocked in LD_BLOCKED {
				if blocked == part {
					fatal(nodes[stmt].pos, "import of '%s' is not supported: module '%s' is not supported until canopy compiles CPython's own Lib/%s.py unmodified", part, part, part)
				}
			}
		}
		guarded_allow_c := ld_allows_c_fallback(ctx.mi)
		if ctx.guarded || ((ctx.func != 0 || .Lazy in nodes[stmt].flags) && guarded_allow_c) {
			loaded_idx, missing_ext := ld_load_guarded(id, found_file, cur, nodes[stmt].pos, guarded_allow_c)
			if loaded_idx < 0 {
				if missing_ext >= 0 {
					ext_missing_note(EXT_RT_UNITS[missing_ext], ext_probe_unit(EXT_RT_UNITS[missing_ext]))
					site.ext_missing = missing_ext + 1
				}
				if ctx.guarded {
					ld_site_fail(site, "ModuleNotFoundError", fmt.aprintf("No module named '%s'", prefix))
				} else {
					if ctx.func == 0 && .Lazy in nodes[stmt].flags {
						site.lazy_deferred = true
					}
					if missing_ext >= 0 {
						ld_site_fail(site, "ImportError", ext_missing_short_msg(EXT_RT_UNITS[missing_ext], ext_probe_unit(EXT_RT_UNITS[missing_ext])))
					} else {
						ld_lib_note(ld_modules[ctx.mi].path, prefix)
						ld_site_fail(site, "ImportError", fmt.aprintf("'%s' requires a C extension module and canopy compiles pure Python only", prefix))
					}
				}
				return -1
			}
			cur = loaded_idx
		} else {
			cur = ld_load(id, found_file, cur, nodes[stmt].pos)
			if ld_guarded_abort {
				return -1
			}
		}
		append(&site.chain, cur)
	}
	return cur
}

// The package a relative import starts from, or an error text.
ld_relative_base :: proc(mi: int, level: u32) -> (base: string, err: string) {
	pkg := ld_modules[mi].pkg
	if mi == 0 || pkg == "" {
		return "", "attempted relative import with no known parent package"
	}
	parts := strings.split(pkg, ".")
	keep := len(parts) - int(level - 1)
	if keep < 1 {
		return "", "attempted relative import beyond top-level package"
	}
	return strings.join(parts[:keep], "."), ""
}

ld_resolve_site :: proc(ctx: Ld_Ctx, stmt: u32) {
	nd := nodes[stmt]
	site := new(Ld_Site)
	site.mi = ctx.mi
	site.func = ctx.func
	site.top = ctx.top
	site.direct = ctx.func == 0 && ctx.depth == 0
	site.chain = make([dynamic]int, 0, 4)
	site.binds = make([dynamic]Ld_Bind, 0, 4)
	if nd.kind == .Import {
		words := list_get(nd.a)
		for i := 0; i + 1 < len(words); i += 2 {
			ld_resolve_import_item(ctx, stmt, site, words[i], words[i + 1])
			if site.err_class != "" || ld_guarded_abort {
				break
			}
		}
	} else {
		ld_resolve_from(ctx, stmt, site)
	}
	if ld_guarded_abort {
		return
	}
	ld_sites[stmt] = site
	append(&ld_pending_sites, stmt)
	ld_sites_gen += 1
	if ctx.func == 0 {
		append(&ld_modules[ctx.mi].sites, stmt)
	}
	only_native := true
	for b in site.binds {
		if b.kind != .Native {
			only_native = false
		}
	}
	if !(ctx.mi == 0 && site.direct && only_native && site.err_class == "") {
		ld_needs_rewrite = true
	}
}

ld_frozen_alias :: proc(ctx: Ld_Ctx, text: string) -> (string, bool) {
	if ld_modules[ctx.mi].name_text == "importlib" && ctx.guarded {
		return "", false
	}
	switch text {
	case "_frozen_importlib":
		return "importlib._bootstrap", true
	case "_frozen_importlib_external":
		return "importlib._bootstrap_external", true
	}
	return "", false
}

ld_resolve_import_item :: proc(ctx: Ld_Ctx, stmt: u32, site: ^Ld_Site, dotted: u32, alias: u32) {
	text := intern_get(dotted)
	if text == "annotationlib" && ld_modules[ctx.mi].name_text == "typing" {
		bound := alias if alias != 0 else dotted
		append(&site.binds, Ld_Bind{kind = .Native, name = bound, attr = intern("_annotationlib"), native = intern("_typing"), alias = alias})
		return
	}
	if ld_native_text(text) {
		if ext, ext_idx, is_ext := ext_unit_for_native_mod(text); is_ext {
			probe := ext_probe_unit(ext)
			if !probe.available {
				bound := alias if alias != 0 else dotted
				if ctx.guarded {
					ext_missing_note(ext, probe)
					site.ext_missing = ext_idx + 1
					ld_site_fail(site, "ModuleNotFoundError", fmt.aprintf("No module named '%s'", text))
					append(&site.unbound, bound)
					return
				}
				if ld_guarded_depth > 0 {
					ld_guarded_abort = true
					ld_guarded_missing_ext = ext_idx
					return
				}
				if ctx.func != 0 && ld_allows_c_fallback(ctx.mi) {
					ext_missing_note(ext, probe)
					site.ext_missing = ext_idx + 1
					ld_site_fail(site, "ImportError", ext_missing_short_msg(ext, probe))
					append(&site.unbound, bound)
					return
				}
				fatal(nodes[stmt].pos, "%s", ext_missing_fatal_msg(text, ext, probe))
			}
		}
		bound := alias if alias != 0 else dotted
		append(&site.binds, Ld_Bind{kind = .Native, name = bound, native = dotted, alias = alias})
		return
	}
	if pybridge_enabled {
		first_seg := text
		dot_i := strings.index_byte(text, '.')
		if dot_i >= 0 {
			first_seg = text[:dot_i]
		}
		if ld_is_bridged_top(ctx, first_seg) {
			pybridge_used = true
			if alias != 0 {
				append(&site.binds, Ld_Bind{kind = .Pybridge, name = alias, native = dotted})
			} else if dot_i >= 0 {
				first_id := intern(first_seg)
				append(&site.binds, Ld_Bind{kind = .Pybridge, name = first_id, native = dotted, alias = first_id})
			} else {
				append(&site.binds, Ld_Bind{kind = .Pybridge, name = dotted, native = dotted})
			}
			return
		}
	}
	resolved_text := text
	is_frozen_alias := false
	if mapped, ok := ld_frozen_alias(ctx, text); ok {
		resolved_text = mapped
		is_frozen_alias = true
	}
	first_at := len(site.chain)
	last := ld_resolve_path(ctx, stmt, site, resolved_text)
	if last > 0 && text == "typing" {
		ld_typing_loaded = true
	}
	if ld_guarded_abort {
		return
	}
	if last < 0 {
		if alias != 0 {
			append(&site.unbound, alias)
		} else if dot := strings.index_byte(text, '.'); dot >= 0 {
			append(&site.unbound, intern(text[:dot]))
		} else {
			append(&site.unbound, dotted)
		}
		if site.lazy_deferred {
			for nm in site.unbound {
				ld_modules[ctx.mi].lazy_err[nm] = site.err_text
			}
		}
		return
	}
	if alias != 0 {
		append(&site.binds, Ld_Bind{kind = .Alias, name = alias, target = last})
		return
	}
	if is_frozen_alias {
		append(&site.binds, Ld_Bind{kind = .Alias, name = dotted, target = last})
		return
	}
	first_text := text
	if dot := strings.index_byte(text, '.'); dot >= 0 {
		first_text = text[:dot]
	}
	append(&site.binds, Ld_Bind{kind = .Alias, name = intern(first_text), target = site.chain[first_at]})
}

ld_resolve_from :: proc(ctx: Ld_Ctx, stmt: u32, site: ^Ld_Site) {
	nd := nodes[stmt]
	text: string
	if nd.b == 0 {
		text = intern_get(nd.a)
		if mapped, ok := ld_frozen_alias(ctx, text); ok {
			text = mapped
		}
	} else {
		base, err := ld_relative_base(ctx.mi, nd.b)
		if err != "" {
			ld_site_fail(site, "ImportError", err)
			return
		}
		text = base
		if nd.a != 0 {
			text = strings.concatenate({base, ".", intern_get(nd.a)})
		}
	}
	names := list_get(nd.c)
	if nd.b == 0 && text == "inspect" && ld_modules[ctx.mi].name_text == "typing" && nd.d == 0 && len(names) == 2 && intern_get(names[0]) == "getattr_static" {
		bound := names[1] if names[1] != 0 else names[0]
		append(&site.binds, Ld_Bind{kind = .Native, name = bound, attr = intern("_getattr_static"), native = intern("_typing"), alias = names[1]})
		return
	}
	if nd.b == 0 && (ld_native_text(text) || (text == "typing" && ld_is_static_typing_from(ctx, stmt, site))) {
		if ext, ext_idx, is_ext := ext_unit_for_native_mod(text); is_ext {
			probe := ext_probe_unit(ext)
			if !probe.available {
				if ctx.guarded {
					ext_missing_note(ext, probe)
					site.ext_missing = ext_idx + 1
					ld_site_fail(site, "ModuleNotFoundError", fmt.aprintf("No module named '%s'", text))
					if nd.d != 1 {
						for i := 0; i + 1 < len(names); i += 2 {
							append(&site.unbound, names[i + 1] if names[i + 1] != 0 else names[i])
						}
					}
					return
				}
				if ld_guarded_depth > 0 {
					ld_guarded_abort = true
					ld_guarded_missing_ext = ext_idx
					return
				}
				if ctx.func != 0 && ld_allows_c_fallback(ctx.mi) {
					ext_missing_note(ext, probe)
					site.ext_missing = ext_idx + 1
					ld_site_fail(site, "ImportError", ext_missing_short_msg(ext, probe))
					if nd.d != 1 {
						for i := 0; i + 1 < len(names); i += 2 {
							append(&site.unbound, names[i + 1] if names[i + 1] != 0 else names[i])
						}
					}
					return
				}
				fatal(nodes[stmt].pos, "%s", ext_missing_fatal_msg(text, ext, probe))
			}
		}
		native := intern(text)
		if nd.d == 1 {
			if text == "math" {
				for nm in ld_public_names() {
					id := intern(nm)
					append(&site.binds, Ld_Bind{kind = .Native, name = id, attr = id, native = native})
				}
			} else if ctx.mi > 0 && native_module_known(text) {
				// the names of the core become names of this module (mangled), as `from math import *` does
				for nm in NATIVE_MODULES[native_find(text)].exports {
					id := intern(nm)
					append(&site.binds, Ld_Bind{kind = .Native, name = id, attr = id, native = native, from_star = true})
				}
			} else {
				append(&site.binds, Ld_Bind{kind = .Native, native = native, star = true})
			}
			return
		}
		for i := 0; i + 1 < len(names); i += 2 {
			bound := names[i + 1] if names[i + 1] != 0 else names[i]
			append(&site.binds, Ld_Bind{kind = .Native, name = bound, attr = names[i], native = native, alias = names[i + 1]})
		}
		return
	}
	if nd.b == 0 && pybridge_enabled {
		first_seg := text
		if dot_i := strings.index_byte(text, '.'); dot_i >= 0 {
			first_seg = text[:dot_i]
		}
		if ld_is_bridged_top(ctx, first_seg) {
			pybridge_used = true
			mod_id := intern(text)
			if nd.d == 1 {
				exports := pybridge_star_exports(text)
				used := make(map[u32]bool, 32, context.temp_allocator)
				all_needed := ld_collect_used_names(ld_modules[ctx.mi].root, &used)
				added := 0
				for exp in exports {
					eid := intern(exp)
					if all_needed || used[eid] {
						append(&site.binds, Ld_Bind{kind = .Pybridge, name = eid, native = mod_id, attr = eid})
						added += 1
					}
				}
				if added == 0 {
					append(&site.binds, Ld_Bind{kind = .Pybridge, name = 0, native = mod_id})
				}
				return
			}
			for i := 0; i + 1 < len(names); i += 2 {
				bound := names[i + 1] if names[i + 1] != 0 else names[i]
				append(&site.binds, Ld_Bind{kind = .Pybridge, name = bound, native = mod_id, attr = names[i]})
			}
			return
		}
	}
	target := ld_resolve_path(ctx, stmt, site, text)
	if target > 0 && text == "typing" {
		ld_typing_loaded = true
	}
	if ld_guarded_abort {
		return
	}
	if target < 0 {
		if nd.d != 1 {
			for i := 0; i + 1 < len(names); i += 2 {
				append(&site.unbound, names[i + 1] if names[i + 1] != 0 else names[i])
			}
			if site.lazy_deferred {
				for nm in site.unbound {
					ld_modules[ctx.mi].lazy_err[nm] = site.err_text
				}
			}
		}
		return
	}
	if nd.d == 1 {
		append(&site.binds, Ld_Bind{kind = .Star, target = target})
		if ctx.func == 0 {
			append(&ld_modules[ctx.mi].star_from, target)
		}
		return
	}
	for i := 0; i + 1 < len(names); i += 2 {
		name := names[i]
		bound := names[i + 1] if names[i + 1] != 0 else name
		target_defines := ld_defines(target, name, 0)
		has_getattr := ld_modules[target].defined[intern("__getattr__")]
		if ld_modules[target].is_package && ((!target_defines && (!has_getattr || ld_in_lib(ld_modules[target].path))) || target == ctx.mi || ld_is_ancestor(target, ctx.mi)) {
			sub_id := intern(strings.concatenate({ld_modules[target].name_text, ".", intern_get(name)}))
			sub_idx, loaded := ld_by_name[sub_id]
			if !loaded {
				sub_found := ld_find_sub(target, intern_get(name))
				if sub_found.kind == .Extension {
					if ctx.guarded && ld_allows_c_fallback(ctx.mi) {
						ld_site_fail(site, "ModuleNotFoundError", fmt.aprintf("No module named '%s'", intern_get(sub_id)))
						for j := i; j + 1 < len(names); j += 2 {
							append(&site.unbound, names[j + 1] if names[j + 1] != 0 else names[j])
						}
						return
					}
					if ld_guarded_depth > 0 && ld_guarded_allow_c {
						ld_guarded_abort = true
						return
					}
					if ctx.func != 0 && ld_allows_c_fallback(ctx.mi) {
						ld_lib_note(ld_modules[ctx.mi].path, intern_get(sub_id))
						ld_site_fail(site, "ImportError", fmt.aprintf("'%s' is a C extension module and canopy compiles pure Python only", intern_get(sub_id)))
						for j := i; j + 1 < len(names); j += 2 {
							append(&site.unbound, names[j + 1] if names[j + 1] != 0 else names[j])
						}
						return
					}
					fatal(nodes[stmt].pos, "import of '%s' is not supported: '%s' is a C extension module (%s) and canopy compiles pure Python only; pass --pybridge to load C extensions via libpython (in a third-party module, an import inside try/except ImportError runs the except branch instead)", intern_get(sub_id), intern_get(sub_id), sub_found.path)
				} else if sub_found.kind != .None {
					sub_allow_c := ld_allows_c_fallback(ctx.mi)
					if ctx.guarded || (ctx.func != 0 && sub_allow_c) {
						missing_ext: int
						sub_idx, missing_ext = ld_load_guarded(sub_id, sub_found, target, nodes[stmt].pos, sub_allow_c)
						if sub_idx < 0 {
							if missing_ext >= 0 {
								ext_missing_note(EXT_RT_UNITS[missing_ext], ext_probe_unit(EXT_RT_UNITS[missing_ext]))
								site.ext_missing = missing_ext + 1
							}
							if ctx.guarded {
								ld_site_fail(site, "ModuleNotFoundError", fmt.aprintf("No module named '%s'", intern_get(sub_id)))
							} else {
								if missing_ext >= 0 {
									ld_site_fail(site, "ImportError", ext_missing_short_msg(EXT_RT_UNITS[missing_ext], ext_probe_unit(EXT_RT_UNITS[missing_ext])))
								} else {
									ld_lib_note(ld_modules[ctx.mi].path, intern_get(sub_id))
									ld_site_fail(site, "ImportError", fmt.aprintf("'%s' requires a C extension module and canopy compiles pure Python only", intern_get(sub_id)))
								}
							}
							for j := i; j + 1 < len(names); j += 2 {
								append(&site.unbound, names[j + 1] if names[j + 1] != 0 else names[j])
							}
							return
						}
						loaded = true
					} else {
						sub_idx = ld_load(sub_id, sub_found, target, nodes[stmt].pos)
						if ld_guarded_abort {
							return
						}
						loaded = true
					}
				}
			}
			if loaded {
				append(&site.chain, sub_idx)
				append(&site.binds, Ld_Bind{kind = .Alias, name = bound, target = sub_idx})
				continue
			}
		}
		append(&site.binds, Ld_Bind{kind = .Attr, name = bound, target = target, attr = name})
	}
}

// ---------------------------------------------------------------------------
// Exports and bindings of module-level imports
// ---------------------------------------------------------------------------

ld_collect_targets :: proc(target: u32, mi: int, kind: Ld_Export_Kind, order: int) {
	nd := nodes[target]
	#partial switch nd.kind {
	case .Name:
		ld_add_export(mi, nd.a, kind, ld_mangle(mi, nd.a), true, order)
	case .Starred:
		ld_collect_targets(nd.a, mi, kind, order)
	case .Tuple_Display, .List_Display:
		for item in list_get(nd.a) {
			ld_collect_targets(item, mi, kind, order)
		}
	}
}

ld_collect_walrus_defs :: proc(expr: u32, mi: int, order: int) {
	if expr == 0 {
		return
	}
	names := make([dynamic]u32, context.temp_allocator)
	rw_collect_walrus(expr, &names)
	for id in names {
		ld_add_export(mi, id, .Global, ld_mangle(mi, id), true, order)
	}
}

ld_collect_defs_stmt :: proc(stmt: u32, mi: int, order: int) {
	nd := nodes[stmt]
	#partial switch nd.kind {
	case .Func_Def:
		ld_add_export(mi, nd.a, .Func, ld_mangle(mi, nd.a), true, order)
	case .Class_Def:
		ld_add_export(mi, nd.a, .Class, ld_mangle(mi, nd.a), true, order)
	case .Expr_Stmt:
		ld_collect_walrus_defs(nd.a, mi, order)
	case .Assert:
		ld_collect_walrus_defs(nd.a, mi, order)
		ld_collect_walrus_defs(nd.b, mi, order)
	case .Assign:
		ld_collect_targets(nd.a, mi, .Global, order)
		for t in list_get(nd.c) {
			ld_collect_targets(t, mi, .Global, order)
		}
		ld_collect_walrus_defs(nd.b, mi, order)
	case .Ann_Assign:
		ld_collect_targets(nd.a, mi, .Global, order)
		ld_collect_walrus_defs(nd.c, mi, order)
	case .Aug_Assign:
		ld_collect_targets(nd.a, mi, .Global, order)
		ld_collect_walrus_defs(nd.b, mi, order)
	case .Try:
		for blk in ck_try_blocks(nd) {
			for s in list_get(blk) {
				ld_collect_defs_stmt(s, mi, order)
			}
		}
	case .For:
		ld_collect_targets(nd.a, mi, .Global, order)
		ld_collect_walrus_defs(nd.b, mi, order)
		for s in list_get(nd.c) {
			ld_collect_defs_stmt(s, mi, order)
		}
	case .If:
		ld_collect_walrus_defs(nd.a, mi, order)
		switch ld_main_guard(mi, nd.a) {
		case 1:
			for s in list_get(nd.c) {
				ld_collect_defs_stmt(s, mi, order)
			}
		case 2:
			for s in list_get(nd.b) {
				ld_collect_defs_stmt(s, mi, order)
			}
		case:
			for s in list_get(nd.b) {
				ld_collect_defs_stmt(s, mi, order)
			}
			for s in list_get(nd.c) {
				ld_collect_defs_stmt(s, mi, order)
			}
		}
	case .While:
		ld_collect_walrus_defs(nd.a, mi, order)
		for s in list_get(nd.b) {
			ld_collect_defs_stmt(s, mi, order)
		}
	}
}

ld_collect_defs_module :: proc(mi: int) {
	for stmt, i in list_get(nodes[ld_modules[mi].root].a) {
		ld_collect_defs_stmt(stmt, mi, i)
	}
}

ld_record_copy :: proc(stmt: u32, dest: u32, src: u32) {
	info := ld_stmt_info[stmt]
	append(&info.copies, [2]u32{dest, src})
	ld_stmt_info[stmt] = info
}

ld_record_call :: proc(stmt: u32, dest: u32, getattr: u32, attr: u32) {
	info := ld_stmt_info[stmt]
	append(&info.calls, [3]u32{dest, getattr, attr})
	ld_stmt_info[stmt] = info
}

ld_record_mod_get :: proc(stmt: u32, dest: u32, mod_name: u32, attr: u32) {
	info := ld_stmt_info[stmt]
	append(&info.mod_gets, [3]u32{dest, mod_name, attr})
	ld_stmt_info[stmt] = info
}

ld_ensure_sys_natmod :: proc() -> u32 {
	sys_id := intern("sys")
	key := "sys|0|0|false"
	if !ld_native_done[key] {
		ld_native_done[strings.clone(key)] = true
		append(&ld_native_pre, node_add(Node{kind = .Import, pos = 0, a = list_add([]u32{sys_id, 0})}))
	}
	return sys_id
}

ld_sys_mod_getattr_expr :: proc(pos: u32, mod_name: u32, attr: u32) -> u32 {
	sys_nm := ld_ensure_sys_natmod()
	mods := node_add(Node{kind = .Attribute, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = sys_nm}), b = intern("modules")})
	mod_obj := node_add(Node{kind = .Subscript, pos = pos, a = mods, b = node_add(Node{kind = .Str_Lit, pos = pos, a = mod_name})})
	return node_add(Node{
		kind = .Call,
		pos  = pos,
		a    = node_add(Node{kind = .Name, pos = pos, a = intern("getattr")}),
		b    = list_add([]u32{mod_obj, node_add(Node{kind = .Str_Lit, pos = pos, a = attr})}),
	})
}

ld_bind_from :: proc(mi: int, stmt: u32, bound: u32, exp: Ld_Export) {
	rec := &ld_modules[mi]
	if exp.kind == .Func || exp.kind == .Class || (exp.kind == .Imported && !rec.defined[bound]) {
		rec.rename[bound] = exp.mangled
		ld_add_export(mi, bound, exp.kind, exp.mangled, false, 0)
		return
	}
	copy_name := ld_mangle(mi, bound)
	rec.rename[bound] = copy_name
	ld_add_export(mi, bound, .Global, copy_name, false, 0)
	ld_record_copy(stmt, copy_name, exp.mangled)
}

ld_missing_name_text :: proc(target: int, attr: u32) -> string {
	// A module whose imports are being computed is still running (it imports itself, or a cycle leads back to it): python3 3.15.3 words the
	// ImportError for a name it does not have yet as for a name of a partly run module (the 'consider renaming' hint inside the script directory).
	if ld_modules[target].computing {
		return ld_partial_text(ld_modules[target], attr)
	}
	if ld_modules[target].is_namespace {
		return fmt.aprintf("cannot import name '%s' from '%s' (unknown location)", intern_get(attr), ld_modules[target].name_text)
	}
	// python3 3.15.3 shows the absolute path of the module file with symlinks resolved (its __file__), not the path the loader found it by.
	_, shown := ld_shadow_view(ld_modules[target])
	return fmt.aprintf("cannot import name '%s' from '%s' (%s)", intern_get(attr), ld_modules[target].name_text, shown)
}

// `from m import n`: n is a name of m's body, or comes from m's `__getattr__`, or the import raises ImportError.
ld_compute_attr :: proc(mi: int, stmt: u32, b: Ld_Bind) {
	if t, is_mod := ld_modules[b.target].user_aliases[b.attr]; is_mod {
		if old, bound_before := ld_modules[mi].user_aliases[b.name]; bound_before && old != t {
			fatal(nodes[stmt].pos, "the name '%s' is bound to two different modules: canopy cannot tell which one a use means", intern_get(b.name))
		}
		ld_modules[mi].user_aliases[b.name] = t
		return
	}
	if ld_modules[b.target].has_dyn_attrs {
		copy_name := ld_mangle(mi, b.name)
		ld_modules[mi].rename[b.name] = copy_name
		ld_add_export(mi, b.name, .Global, copy_name, false, 0)
		ld_record_mod_get(stmt, copy_name, intern(ld_shown_name(b.target)), b.attr)
		return
	}
	exp, found := ld_modules[b.target].exports[b.attr]
	if found {
		ld_bind_from(mi, stmt, b.name, exp)
		return
	}
	getattr_exp, has_getattr := ld_modules[b.target].exports[intern("__getattr__")]
	if has_getattr {
		copy_name := ld_mangle(mi, b.name)
		ld_modules[mi].rename[b.name] = copy_name
		ld_add_export(mi, b.name, .Global, copy_name, false, 0)
		ld_record_call(stmt, copy_name, getattr_exp.mangled, b.attr)
		return
	}
	if ld_modules[b.target].self_replaced || (ld_globals_mods[b.target] && ld_allows_c_fallback(b.target)) {
		copy_name := ld_mangle(mi, b.name)
		ld_modules[mi].rename[b.name] = copy_name
		ld_add_export(mi, b.name, .Global, copy_name, false, 0)
		ld_record_mod_get(stmt, copy_name, intern(ld_shown_name(b.target)), b.attr)
		return
	}
	if err_txt, is_lazy_err := ld_modules[b.target].lazy_err[b.attr]; is_lazy_err {
		ld_modules[mi].lazy_err[b.name] = err_txt
		return
	}
	ld_site_error(stmt, "ImportError", ld_missing_name_text(b.target, b.attr))
}

// The names `from m import *` binds: __all__ when the module has one, else every public name of its body.
ld_star_names :: proc(target: int, pos: u32) -> [dynamic]u32 {
	rec := ld_modules[target]
	out := make([dynamic]u32, 0, 16, context.temp_allocator)
	if rec.all_bad {
		if !ld_in_lib(rec.path) {
			fatal(pos, "'from %s import *' is not supported: the __all__ of the module is not a literal list or tuple of strings", rec.name_text)
		}
	} else if rec.has_all {
		for nm in rec.all_names {
			append(&out, nm)
		}
		return out
	}
	for nm in rec.export_order {
		text := intern_get(nm)
		if len(text) > 0 && text[0] == '_' {
			continue
		}
		append(&out, nm)
	}
	return out
}

// The checker sees math (and the sys and typing forms it accepts) as a statement at the top level of the flat module. A native
// import anywhere else, or in a module other than the main file, gets a module-unique alias and is moved to the start.
ld_native_name :: proc(mi: int, name: u32, direct: bool) -> u32 {
	if mi > 0 {
		return ld_mangle(mi, name)
	}
	if direct {
		return name
	}
	return intern(strings.concatenate({"__canopy_nat_", intern_get(name)}))
}

ld_compute_native :: proc(mi: int, site: ^Ld_Site, b: Ld_Bind) {
	if intern_get(b.native) == "sys" && b.attr == 0 && b.alias != 0 && ld_allows_c_fallback(mi) {
		// CPython Lib modules write `import sys as _sys`: alias `_sys` directly to `sys`.
		ld_modules[mi].rename[b.name] = intern("sys")
		return
	}
	if intern_get(b.native) == "sys" && b.attr != 0 && !b.star && ld_allows_c_fallback(mi) {
		mangled := ld_native_name(mi, b.name, false)
		ld_modules[mi].rename[b.name] = mangled
		ld_add_export(mi, b.name, .Global, mangled, false, 0)
		return
	}
	if intern_get(b.native) != "math" && !native_module_known(intern_get(b.native)) {
		return
	}
	if b.attr == 0 && !b.star && native_module_known(intern_get(b.native)) && (b.name in ld_modules[mi].exports) {
		// The module also assigns to this name (e.g. shutil.py: `posix = None; if ...: import posix`). Keep it as a variable.
		return
	}
	renamed := mi > 0 || !site.direct
	mangled := ld_native_name(mi, b.name, site.direct)
	if renamed {
		ld_modules[mi].rename[b.name] = mangled
	}
	if b.attr != 0 {
		ld_add_export(mi, b.name, .Imported, mangled, false, 0)
	}
	if intern_get(b.native) == "math" {
		ld_modules[mi].non_value_exports[b.name] = true
	}
}

ld_compute_site :: proc(mi: int, stmt: u32, site: ^Ld_Site) {
	// In CPython, importing a submodule binds its leaf name on the parent package (e.g. `from .base_events import *` in asyncio/__init__.py binds `base_events`).
	if ld_modules[mi].is_package {
		for t in site.chain {
			cur := t
			for cur >= 0 && ld_modules[cur].parent != mi {
				cur = ld_modules[cur].parent
			}
			if cur >= 0 && ld_modules[cur].parent == mi {
				tname := ld_modules[cur].name_text
				dot := strings.last_index_byte(tname, '.')
				leaf_id := intern(tname[dot + 1:] if dot >= 0 else tname)
				if !(leaf_id in ld_modules[mi].exports) && !(leaf_id in ld_modules[mi].defined) {
					if _, exists := ld_modules[mi].user_aliases[leaf_id]; !exists {
						ld_modules[mi].user_aliases[leaf_id] = cur
					}
				}
			}
		}
	}
	for b in site.binds {
		switch b.kind {
		case .Alias:
			if old, bound_before := ld_modules[mi].user_aliases[b.name]; bound_before && old != b.target {
				fatal(nodes[stmt].pos, "the name '%s' is bound to two different modules: canopy cannot tell which one a use means", intern_get(b.name))
			}
			ld_modules[mi].user_aliases[b.name] = b.target
		case .Attr:
			ld_compute_attr(mi, stmt, b)
		case .Star:
			if !ld_modules[b.target].has_dyn_attrs {
				for nm in ld_star_names(b.target, nodes[stmt].pos) {
					ld_compute_attr(mi, stmt, Ld_Bind{kind = .Attr, name = nm, target = b.target, attr = nm})
				}
			}
		case .Native:
			// Re-apply in statement order so `from _warnings import warn` overrides an earlier `from _py_warnings import warn`.
			ld_compute_native(mi, site, b)
		case .Pybridge:
			if b.name != 0 {
				mangled := ld_mangle(mi, b.name)
				ld_modules[mi].rename[b.name] = mangled
				ld_add_export(mi, b.name, .Global, mangled, false, site.top)
			}
		}
	}
	if site.err_class != "" && !site.lazy_deferred {
		for nm in site.unbound {
			ld_modules[mi].unbound_imports[nm] = true
		}
	}
}

ld_compute :: proc(mi: int) {
	if ld_modules[mi].computed || ld_modules[mi].computing {
		return
	}
	ld_modules[mi].computing = true
	// Register native re-exports before recursing so circular submodules (e.g. ctypes._endian importing Array/Structure/Union from ctypes) see them.
	for stmt in ld_modules[mi].sites {
		site := ld_sites[stmt]
		for b in site.binds {
			if b.kind == .Native {
				ld_compute_native(mi, site, b)
			}
		}
	}
	for stmt in ld_modules[mi].sites {
		site := ld_sites[stmt]
		for t in site.chain {
			if t != mi {
				ld_compute(t)
			}
		}
		ld_compute_site(mi, stmt, site)
	}
	if rep := ld_modules[mi].replaced_by; rep >= 0 && rep != mi {
		ld_compute(rep)
		for nm in ld_modules[rep].export_order {
			if exp, ok := ld_modules[rep].exports[nm]; ok {
				if _, exists := ld_modules[mi].exports[nm]; !exists {
					ld_modules[mi].exports[nm] = exp
					append(&ld_modules[mi].export_order, nm)
				}
			}
		}
		for nm, v in ld_modules[rep].dyn_attrs {
			if v {
				ld_modules[mi].dyn_attrs[nm] = true
			}
		}
		if ld_modules[rep].has_all && !ld_modules[mi].has_all {
			ld_modules[mi].has_all = true
			for nm in ld_modules[rep].all_names {
				append(&ld_modules[mi].all_names, nm)
			}
		}
	}
	ld_modules[mi].computed = true
	ld_modules[mi].computing = false
}

// ---------------------------------------------------------------------------
// Modules whose body has no import-time effect (their body can run at the start of the program)
// ---------------------------------------------------------------------------

ld_pure :: proc(n: u32) -> bool {
	if n == 0 {
		return true
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Name, .Ellipsis_Lit:
		return true
	case .Unary, .Attribute:
		return ld_pure(nd.a)
	case .Binary:
		#partial switch nd.op {
		case .Div, .Floor_Div, .Mod, .Pow, .Shl, .Shr:
			rhs := nodes[nd.b]
			if rhs.kind != .Int_Lit || rhs.a == 0 {
				return false
			}
		}
		return ld_pure(nd.a) && ld_pure(nd.b)
	case .Bool_Op:
		return ld_pure(nd.a) && ld_pure(nd.b)
	case .Compare:
		if !ld_pure(nd.a) {
			return false
		}
		words := list_get(nd.b)
		for i := 1; i < len(words); i += 2 {
			if !ld_pure(words[i]) {
				return false
			}
		}
		return true
	case .If_Exp:
		return ld_pure(nd.a) && ld_pure(nd.b) && ld_pure(nd.c)
	case .List_Display, .Tuple_Display, .Set_Display:
		for item in list_get(nd.a) {
			if !ld_pure(item) {
				return false
			}
		}
		return true
	case .Dict_Display:
		for item in list_get(nd.a) {
			if !ld_pure(item) {
				return false
			}
		}
		return true
	case .Lambda:
		params := list_get(nd.a)
		for k := 0; k + 2 < len(params); k += 3 {
			_, default := param_split(params[k + 1])
			if !ld_pure(default) {
				return false
			}
		}
		return true
	case .Call:
		// the `e = __canopy_exc()` the parser puts first in an `except T as e` body
		return nodes[nd.a].kind == .Name && intern_get(nodes[nd.a].a) == "__canopy_exc" && len(list_get(nd.b)) == 0
	}
	return false
}

ld_inert_params :: proc(ref: u32) -> bool {
	params := list_get(ref)
	for k := 0; k + 2 < len(params); k += 3 {
		_, default := param_split(params[k + 1])
		if !ld_pure(default) {
			return false
		}
	}
	return true
}

ld_inert_list :: proc(mi: int, ref: u32) -> bool {
	for s in list_get(ref) {
		nd := nodes[s]
		#partial switch nd.kind {
		case .Pass, .Import, .Import_From:
			continue
		case .Func_Def:
			if !ld_inert_params(nd.b) {
				return false
			}
		case .Class_Def:
			if len(list_get(nd.e)) != 0 || !ld_inert_list(mi, nd.b) {
				return false
			}
		case .Assign:
			if nodes[nd.a].kind != .Name || !ld_pure(nd.b) {
				return false
			}
			for t in list_get(nd.c) {
				if nodes[t].kind != .Name {
					return false
				}
			}
		case .Ann_Assign, .Aug_Assign:
			if nodes[nd.a].kind != .Name {
				return false
			}
			value := nd.c if nd.kind == .Ann_Assign else nd.b
			if !ld_pure(value) {
				return false
			}
		case .Expr_Stmt:
			kind := nodes[nd.a].kind
			if kind != .Str_Lit && kind != .Ellipsis_Lit {
				return false
			}
		case .If:
			switch ld_main_guard(mi, nd.a) {
			case 1:
				if !ld_inert_list(mi, nd.c) {
					return false
				}
			case 2:
				if !ld_inert_list(mi, nd.b) {
					return false
				}
			case:
				if !ld_pure(nd.a) || !ld_inert_list(mi, nd.b) || !ld_inert_list(mi, nd.c) {
					return false
				}
			}
		case .Try:
			if !ld_inert_list(mi, nd.a) || !ld_inert_list(mi, nd.c) || !ld_inert_list(mi, nd.d) {
				return false
			}
			for h in list_get(nd.b) {
				if !ld_pure(nodes[h].a) || !ld_inert_list(mi, nodes[h].c) {
					return false
				}
			}
		case:
			return false
		}
	}
	return true
}

ld_inert :: proc(mi: int) -> bool {
	state := ld_modules[mi].inert
	if state == 1 {
		return true
	}
	if state != 0 {
		return false
	}
	if ld_modules[mi].has_dyn_attrs || len(ld_modules[mi].dyn_star_from) > 0 {
		ld_modules[mi].inert = 2
		return false
	}
	ld_modules[mi].inert = 3
	ok := ld_inert_list(mi, nodes[ld_modules[mi].root].a)
	if ok {
		for stmt in ld_modules[mi].sites {
			for t in ld_sites[stmt].chain {
				if t != mi && !ld_inert(t) {
					ok = false
				}
			}
		}
	}
	ld_modules[mi].inert = 1 if ok else 2
	return ok
}

// Every module whose body has no import-time effect runs at the start of the program: the position of its body cannot be seen, so it needs no flag and no
// init function wherever (and however often) the program imports it. The other modules run where the first import that executes is (modules_dyn.odin).
ld_decide_hoists :: proc() {
	for mi in 1 ..< len(ld_modules) {
		if ld_inert(mi) {
			ld_modules[mi].hoist = true
		}
	}
}

// ---------------------------------------------------------------------------
// Output: rewriting names, expanding imports
// ---------------------------------------------------------------------------

Rw_Fscope :: struct {
	on:     bool,
	alias:  map[u32]int,
	rename: map[u32]u32,
}

rw_mi:      int
rw_shadow:  [dynamic]u32
rw_f:       Rw_Fscope
rw_in_func: u32
rw_cond:    int // how many if, loop or except blocks enclose the import statement being rewritten
rw_in_ann:  int // > 0 while rewriting a type annotation (PEP 563 / PEP 649: not eagerly evaluated at def/class time)

rw_is_shadow :: proc(name: u32) -> bool {
	for s in rw_shadow {
		if s == name {
			return true
		}
	}
	return false
}

rw_push_shadow :: proc(name: u32) {
	if !rw_is_shadow(name) {
		append(&rw_shadow, name)
	}
}

rw_rename_name :: proc(name: u32) -> u32 {
	if m, ok := ld_modules[rw_mi].rename[name]; ok {
		return m
	}
	return name
}

rw_target_names :: proc(t: u32, names: ^[dynamic]u32) {
	nd := nodes[t]
	#partial switch nd.kind {
	case .Name:
		if .Global_Target not_in nd.flags { // `global x` in a function: x is the module variable, not a local
			append(names, nd.a)
		}
	case .Starred:
		rw_target_names(nd.a, names)
	case .Tuple_Display, .List_Display:
		for item in list_get(nd.a) {
			rw_target_names(item, names)
		}
	}
}

rw_collect_walrus :: proc(e: u32, names: ^[dynamic]u32) {
	if e == 0 {
		return
	}
	nd := nodes[e]
	#partial switch nd.kind {
	case .Walrus:
		rw_target_names(nd.a, names)
		rw_collect_walrus(nd.b, names)
	case .Unary, .Starred:
		rw_collect_walrus(nd.a, names)
	case .Binary, .Bool_Op:
		rw_collect_walrus(nd.a, names)
		rw_collect_walrus(nd.b, names)
	case .Compare:
		rw_collect_walrus(nd.a, names)
		words := list_get(nd.b)
		for i := 1; i < len(words); i += 2 {
			rw_collect_walrus(words[i], names)
		}
	case .If_Exp:
		rw_collect_walrus(nd.a, names)
		rw_collect_walrus(nd.b, names)
		rw_collect_walrus(nd.c, names)
	case .Call:
		rw_collect_walrus(nd.a, names)
		for item in list_get(nd.b) {
			rw_collect_walrus(item, names)
		}
		kws := list_get(nd.c)
		for k := 0; k + 1 < len(kws); k += 2 {
			rw_collect_walrus(kws[k + 1], names)
		}
	case .Attribute:
		rw_collect_walrus(nd.a, names)
	case .Subscript:
		rw_collect_walrus(nd.a, names)
		rw_collect_walrus(nd.b, names)
	case .Slice:
		rw_collect_walrus(nd.a, names)
		rw_collect_walrus(nd.b, names)
		rw_collect_walrus(nd.c, names)
	case .List_Display, .Tuple_Display, .Set_Display:
		for item in list_get(nd.a) {
			rw_collect_walrus(item, names)
		}
	case .Dict_Display:
		pairs := list_get(nd.a)
		for i := 0; i + 1 < len(pairs); i += 2 {
			rw_collect_walrus(pairs[i], names)
			rw_collect_walrus(pairs[i + 1], names)
		}
	case .List_Comp, .Gen_Exp:
		for clause in list_get(nd.b) {
			cf := nodes[clause]
			rw_collect_walrus(cf.b, names)
			for cond in list_get(cf.c) {
				rw_collect_walrus(cond, names)
			}
		}
		rw_collect_walrus(nd.a, names)
	}
}

rw_collect_locals :: proc(stmt: u32, names: ^[dynamic]u32) {
	nd := nodes[stmt]
	#partial switch nd.kind {
	case .Expr_Stmt, .Return:
		rw_collect_walrus(nd.a, names)
	case .Assert:
		rw_collect_walrus(nd.a, names)
		rw_collect_walrus(nd.b, names)
	case .Assign:
		rw_target_names(nd.a, names)
		for t in list_get(nd.c) {
			rw_target_names(t, names)
		}
		rw_collect_walrus(nd.b, names)
	case .Ann_Assign, .Aug_Assign:
		rw_target_names(nd.a, names)
		rw_collect_walrus(nd.c if nd.kind == .Ann_Assign else nd.b, names)
	case .Try:
		for blk in ck_try_blocks(nd) {
			for s in list_get(blk) {
				rw_collect_locals(s, names)
			}
		}
	case .For:
		rw_target_names(nd.a, names)
		rw_collect_walrus(nd.b, names)
		for s in list_get(nd.c) {
			rw_collect_locals(s, names)
		}
		for s in list_get(nd.d) {
			rw_collect_locals(s, names)
		}
	case .If:
		rw_collect_walrus(nd.a, names)
		for s in list_get(nd.b) {
			rw_collect_locals(s, names)
		}
		for s in list_get(nd.c) {
			rw_collect_locals(s, names)
		}
	case .While:
		rw_collect_walrus(nd.a, names)
		for s in list_get(nd.b) {
			rw_collect_locals(s, names)
		}
		for s in list_get(nd.c) {
			rw_collect_locals(s, names)
		}
	}
}

// Does the statement list mention the name anywhere (a read, a target, the name of a def or a class)?
rw_mentions_name :: proc(ref: u32, name: u32) -> bool {
	for s in list_get(ref) {
		nd := nodes[s]
		#partial switch nd.kind {
		case .Func_Def, .Class_Def:
			if nd.a == name {
				return true
			}
		case .If:
			if rw_mentions_name(nd.b, name) || rw_mentions_name(nd.c, name) {
				return true
			}
		case .While:
			if rw_mentions_name(nd.b, name) {
				return true
			}
		case .For:
			if rw_mentions_name(nd.c, name) {
				return true
			}
		case .Try:
			for blk in ck_try_blocks(nd) {
				if rw_mentions_name(blk, name) {
					return true
				}
			}
		}
		if ck_mentions(s, name, false) {
			return true
		}
	}
	return false
}

// Collect every Name id mentioned anywhere in `n` (matching `ck_mentions` + `rw_mentions_name` in one linear pass).
rw_collect_mentioned_node :: proc(n: u32, seen: ^map[u32]struct{}) {
	if n == 0 {
		return
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Name:
		seen[nd.a] = {}
	case .Func_Def, .Class_Def:
		seen[nd.a] = {}
	case .Return, .Unary, .Attribute, .Expr_Stmt:
		rw_collect_mentioned_node(nd.a, seen)
	case .Binary, .Bool_Op, .Subscript, .Aug_Assign, .Assert, .Walrus, .Raise:
		rw_collect_mentioned_node(nd.a, seen)
		rw_collect_mentioned_node(nd.b, seen)
	case .If_Exp, .Slice:
		rw_collect_mentioned_node(nd.a, seen)
		rw_collect_mentioned_node(nd.b, seen)
		rw_collect_mentioned_node(nd.c, seen)
	case .Ann_Assign:
		rw_collect_mentioned_node(nd.a, seen)
		rw_collect_mentioned_node(nd.c, seen)
	case .Lambda:
		rw_collect_mentioned_node(nd.b, seen)
	case .Compare:
		rw_collect_mentioned_node(nd.a, seen)
		ops := list_get(nd.b)
		for i := 1; i < len(ops); i += 2 {
			rw_collect_mentioned_node(ops[i], seen)
		}
	case .Call:
		rw_collect_mentioned_node(nd.a, seen)
		rw_collect_mentioned_list(nd.b, seen)
		keywords := list_get(nd.c)
		for i := 1; i < len(keywords); i += 2 {
			rw_collect_mentioned_node(keywords[i], seen)
		}
	case .List_Display, .Tuple_Display, .Dict_Display, .Del:
		rw_collect_mentioned_list(nd.a, seen)
	case .Assign:
		rw_collect_mentioned_node(nd.a, seen)
		rw_collect_mentioned_node(nd.b, seen)
		rw_collect_mentioned_list(nd.c, seen)
	case .If:
		rw_collect_mentioned_node(nd.a, seen)
		rw_collect_mentioned_list(nd.b, seen)
		rw_collect_mentioned_list(nd.c, seen)
	case .While:
		rw_collect_mentioned_node(nd.a, seen)
		rw_collect_mentioned_list(nd.b, seen)
	case .For:
		rw_collect_mentioned_node(nd.a, seen)
		rw_collect_mentioned_node(nd.b, seen)
		rw_collect_mentioned_list(nd.c, seen)
	case .Try:
		for blk in ck_try_blocks(nd) {
			rw_collect_mentioned_list(blk, seen)
		}
		for h in list_get(nd.b) {
			rw_collect_mentioned_node(nodes[h].a, seen)
		}
	case .List_Comp, .Gen_Exp:
		rw_collect_mentioned_node(nd.a, seen)
		for clause in list_get(nd.b) {
			cn := nodes[clause]
			rw_collect_mentioned_node(cn.a, seen)
			rw_collect_mentioned_node(cn.b, seen)
			rw_collect_mentioned_list(cn.c, seen)
		}
	}
}

rw_collect_mentioned_list :: proc(ref: u32, seen: ^map[u32]struct{}) {
	for item in list_get(ref) {
		rw_collect_mentioned_node(item, seen)
	}
}

rw_prune_class_dict :: proc(fn: u32) {
	stmts := list_get(nodes[fn].c)
	if len(stmts) == 0 || nodes[stmts[len(stmts) - 1]].kind != .Return {
		return
	}
	ret := nodes[stmts[len(stmts) - 1]]
	if ret.a == 0 || nodes[ret.a].kind != .Dict_Display {
		return
	}
	head := list_get(nodes[ret.a].a)
	if len(head) < 2 || nodes[head[0]].kind != .Str_Lit || intern_get(nodes[head[0]].a) != "__module__" {
		return
	}
	items := list_get(nodes[ret.a].a)
	has_cb := false
	for i := 0; i + 1 < len(items); i += 2 {
		v := nodes[items[i + 1]]
		if v.kind == .Name && strings.contains(intern_get(v.a), "__canopy_cb") {
			has_cb = true
			break
		}
	}
	if !has_cb {
		return
	}
	mentioned := make(map[u32]struct{}, len(items), context.temp_allocator)
	for s in stmts[:len(stmts) - 1] {
		rw_collect_mentioned_node(s, &mentioned)
	}
	kept := make([dynamic]u32, 0, len(items), context.temp_allocator)
	for i := 0; i + 1 < len(items); i += 2 {
		v := nodes[items[i + 1]]
		if v.kind == .Name && strings.contains(intern_get(v.a), "__canopy_cb") && v.a not_in mentioned {
			continue
		}
		append(&kept, items[i], items[i + 1])
	}
	if len(kept) != len(items) {
		nodes[ret.a].a = list_add(kept[:]) if len(kept) > 0 else 0
	}
}

ld_child_module :: proc(parent: int, name: u32) -> (int, bool) {
	id := intern(strings.concatenate({ld_modules[parent].name_text, ".", intern_get(name)}))
	idx, found := ld_by_name[id]
	return idx, found
}

// Does the expression denote a module: a module name (an alias in scope), or `pkg.sub` for a submodule of a package?
rw_module_ref :: proc(n: u32) -> (int, bool) {
	nd := nodes[n]
	#partial switch nd.kind {
	case .Name:
		if rw_f.on {
			if t, is_alias := rw_f.alias[nd.a]; is_alias {
				return t, true
			}
			if nd.a in rw_f.rename {
				return 0, false
			}
		}
		if rw_is_shadow(nd.a) {
			return 0, false
		}
		if t, is_alias := ld_modules[rw_mi].user_aliases[nd.a]; is_alias {
			return t, true
		}
	case .Attribute:
		parent, is_module := rw_module_ref(nd.a)
		if is_module && !(nd.b in ld_modules[parent].exports) {
			if t, is_alias := ld_modules[parent].user_aliases[nd.b]; is_alias {
				return t, true
			}
			if sub, found := ld_child_module(parent, nd.b); found {
				return sub, true
			}
		}
	}
	return 0, false
}

// Replace a module reference used as a runtime value with a call to `__canopy_getmod_<target>()`.
rw_module_value :: proc(n: u32, target: int) {
	nd := nodes[n]
	fn_name, ok := ld_mod_obj_fn[target]
	if !ok {
		fn_name = intern(fmt.tprintf("__canopy_getmod_%d", target))
		ld_mod_obj_fn[target] = fn_name
		append(&ld_mod_obj_targets, target)
	}
	callee := node_add(Node{kind = .Name, pos = nd.pos, a = fn_name})
	nodes[n] = Node{kind = .Call, pos = nd.pos, a = callee, b = 0}
}

// Emit `__canopy_modobj_<t> = None` and `def __canopy_getmod_<t>(): ...` for every pure-Python module used as a value.
ld_emit_mod_objs :: proc(out: ^[dynamic]u32) {
	top_func_state := make(map[u64]u8, len(ld_funcs), context.temp_allocator)
	for f in ld_funcs {
		if f.cls == 0 {
			k := ld_ref_key(f.mi, f.name)
			v := top_func_state[k] | 1
			if f.scanned {
				v |= 2
			}
			top_func_state[k] = v
		}
	}
	for target in ld_mod_obj_targets {
		rec := ld_modules[target]
		pos := rec.base
		var_name := intern(fmt.tprintf("__canopy_modobj_%d", target))
		fn_name := ld_mod_obj_fn[target]
		m_name := intern("__canopy_m")
		// __canopy_modobj_<t> = None
		decl := node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = var_name}), b = node_add(Node{kind = .None_Lit, pos = pos})})
		append(out, decl)
		// if __canopy_modobj_<t> is None:
		if_body := make([dynamic]u32, 0, len(rec.export_order) + 2)
		m_origin := rec.path if !rec.is_namespace else ""
		m_dir := rec.dir if rec.is_package else ""
		mk := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("__canopy_mkmod")}), b = list_add([]u32{
			node_add(Node{kind = .Str_Lit, pos = pos, a = intern(ld_shown_name(target))}),
			node_add(Node{kind = .Str_Lit, pos = pos, a = intern(m_origin)}),
			node_add(Node{kind = .Str_Lit, pos = pos, a = intern(m_dir)}),
			node_add(Node{kind = .Str_Lit, pos = pos, a = intern(rec.pkg)}),
		})})
		append(&if_body, node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = m_name}), b = mk}))
		append(&if_body, node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = var_name, flags = {.Global_Target}}), b = node_add(Node{kind = .Name, pos = pos, a = m_name})}))
		if !rec.has_dyn_attrs {
			for nat in rec.native_stars {
				ntext := intern_get(nat)
				alias_nm := intern(strings.concatenate({"__canopy_natmod_", ntext}))
				key := fmt.tprintf("%s|0|%d|false", ntext, alias_nm)
				if !ld_native_done[key] {
					ld_native_done[strings.clone(key)] = true
					append(&ld_native_pre, node_add(Node{kind = .Import, pos = 0, a = list_add([]u32{nat, alias_nm})}))
				}
				m_dict := node_add(Node{kind = .Attribute, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = m_name}), b = intern("__dict__")})
				n_dict := node_add(Node{kind = .Attribute, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = alias_nm}), b = intern("__dict__")})
				upd := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Attribute, pos = pos, a = m_dict, b = intern("update")}), b = list_add([]u32{n_dict})})
				append(&if_body, node_add(Node{kind = .Expr_Stmt, pos = pos, a = upd}))
			}
			modset_nm := intern("__canopy_mod_set")
			for nm in rec.export_order {
				if nm == u32(Name_Id.Dunder_Name) || (nm in rec.native_absent && !rec.defined[nm]) || nm in rec.non_value_exports {
					continue
				}
				nm_txt := intern_get(nm)
				if strings.has_prefix(nm_txt, "__canopy_fn") ||
				   strings.has_prefix(nm_txt, "__canopy_cbody") ||
				   strings.has_prefix(nm_txt, "__canopy_cdef") ||
				   strings.has_prefix(nm_txt, "__canopy_deco") ||
				   strings.has_prefix(nm_txt, "__canopy_bases") ||
				   strings.has_prefix(nm_txt, "__canopy_prep") ||
				   strings.has_prefix(nm_txt, "__canopy_dc") {
					continue
				}
				exp, found := rec.exports[nm]
				if !found || exp.mangled == 0 {
					continue
				}
				if ld_in_lib(rec.path) && rec.name_text != "codecs" && !ld_mod_ref(target, nm, 0) && !ld_attr_refs[nm] {
					continue
				}
				if ld_allows_c_fallback(target) && exp.kind == .Func {
					st := top_func_state[ld_ref_key(target, nm)]
					if (st & 1) != 0 && (st & 2) == 0 {
						continue
					}
				}
				call_sa := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = modset_nm}), b = list_add([]u32{
					node_add(Node{kind = .Name, pos = pos, a = m_name}),
					node_add(Node{kind = .Str_Lit, pos = pos, a = nm}),
					node_add(Node{kind = .Name, pos = pos, a = exp.mangled}),
				})})
				append(&if_body, node_add(Node{kind = .Expr_Stmt, pos = pos, a = call_sa}))
			}
		}
		cond := node_add(Node{kind = .Compare, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = var_name}), b = list_add([]u32{u32(Op.Is), node_add(Node{kind = .None_Lit, pos = pos})})})
		if_stmt := node_add(Node{kind = .If, pos = pos, a = cond, b = list_add(if_body[:])})
		ret_val := node_add(Node{kind = .Name, pos = pos, a = var_name})
		if rec.self_replaced {
			sys_nm := ld_ensure_sys_natmod()
			mods := node_add(Node{kind = .Attribute, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = sys_nm}), b = intern("modules")})
			get_m := node_add(Node{kind = .Attribute, pos = pos, a = mods, b = intern("get")})
			ret_val = node_add(Node{kind = .Call, pos = pos, a = get_m, b = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = pos, a = intern(ld_shown_name(target))}), ret_val})})
		}
		ret_stmt := node_add(Node{kind = .Return, pos = pos, a = ret_val})
		fn_def := node_add(Node{kind = .Func_Def, pos = pos, a = fn_name, b = 0, c = list_add([]u32{if_stmt, ret_stmt}), d = 0})
		append(out, fn_def)
	}
}

// `m.name` where m is a module: the module's own (mangled) global, or the module's `__getattr__('name')`.
rw_module_attr :: proc(n: u32, target: int) {
	nd := nodes[n]
	if nd.b == u32(Name_Id.Dunder_Name) {
		nodes[n] = Node{kind = .Str_Lit, pos = nd.pos, a = intern(ld_shown_name(target))}
		return
	}
	if nd.b == intern("__package__") {
		nodes[n] = Node{kind = .Str_Lit, pos = nd.pos, a = intern(ld_modules[target].pkg)}
		return
	}
	if nd.b == intern("__file__") && ld_modules[target].path != "" {
		if _, has_file_exp := ld_modules[target].exports[nd.b]; !has_file_exp {
			nodes[n] = Node{kind = .Str_Lit, pos = nd.pos, a = intern(ld_modules[target].path)}
			return
		}
	}
	if nd.b == intern("__dict__") {
		mod_call := node_add(Node{kind = .Name, pos = nd.pos, a = intern("__canopy_mod")})
		rw_module_value(mod_call, target)
		nodes[n] = Node{kind = .Attribute, pos = nd.pos, a = mod_call, b = nd.b}
		return
	}
	if nd.b == intern("__path__") && ld_modules[target].is_package {
		mod_call := node_add(Node{kind = .Name, pos = nd.pos, a = intern("__canopy_mod")})
		rw_module_value(mod_call, target)
		nodes[n] = Node{kind = .Attribute, pos = nd.pos, a = mod_call, b = nd.b}
		return
	}
	if nd.b == intern("__spec__") || nd.b == intern("__loader__") {
		mod_call := node_add(Node{kind = .Name, pos = nd.pos, a = intern("__canopy_mod")})
		rw_module_value(mod_call, target)
		nodes[n] = Node{kind = .Attribute, pos = nd.pos, a = mod_call, b = nd.b}
		return
	}
	if ld_modules[target].dyn_attrs[nd.b] {
		mod_call := node_add(Node{kind = .Name, pos = nd.pos, a = intern("__canopy_mod")})
		rw_module_value(mod_call, target)
		nodes[n] = Node{kind = .Attribute, pos = nd.pos, a = mod_call, b = nd.b}
		return
	}
	if exp, found := ld_modules[target].exports[nd.b]; found {
		nodes[n] = Node{kind = .Name, pos = nd.pos, a = exp.mangled, e = intern(ld_modules[target].name_text), f = nd.b}
		return
	}
	if nd.b == intern("__doc__") {
		if strip_docstrings {
			nodes[n] = Node{kind = .None_Lit, pos = nd.pos}
			return
		}
		root := ld_modules[target].root
		if root != 0 {
			stmts := list_get(nodes[root].a)
			if len(stmts) > 0 && nodes[stmts[0]].kind == .Expr_Stmt {
				e := nodes[stmts[0]].a
				if nodes[e].kind == .Str_Lit {
					if clean, ok := ck_clean_doc(intern_get(nodes[e].a)); ok {
						nodes[n] = Node{kind = .Str_Lit, pos = nd.pos, a = intern(clean)}
						return
					}
					nodes[n] = Node{kind = .Str_Lit, pos = nd.pos, a = nodes[e].a}
					return
				}
			}
		}
		nodes[n] = Node{kind = .None_Lit, pos = nd.pos}
		return
	}
	if sub, is_sub := ld_child_module(target, nd.b); is_sub {
		rw_module_value(n, sub)
		return
	}
	if getattr_exp, has_getattr := ld_modules[target].exports[intern("__getattr__")]; has_getattr {
		callee := node_add(Node{kind = .Name, pos = nd.pos, a = getattr_exp.mangled})
		arg := node_add(Node{kind = .Str_Lit, pos = nd.pos, a = nd.b})
		nodes[n] = Node{kind = .Call, pos = nd.pos, a = callee, b = list_add([]u32{arg})}
		return
	}
	if ld_modules[target].self_replaced {
		call := ld_sys_mod_getattr_expr(nd.pos, intern(ld_shown_name(target)), nd.b)
		nodes[n] = nodes[call]
		return
	}
	if ld_modules[target].has_dyn_attrs || (ld_globals_mods[target] && ld_allows_c_fallback(target)) {
		mod_call := node_add(Node{kind = .Name, pos = nd.pos, a = intern("__canopy_mod")})
		rw_module_value(mod_call, target)
		nodes[n] = Node{kind = .Attribute, pos = nd.pos, a = mod_call, b = nd.b}
		return
	}
	if err_txt, is_lazy_err := ld_modules[target].lazy_err[nd.b]; is_lazy_err {
		read := ld_lazy_err_read(nd.pos, err_txt)
		nodes[n] = nodes[read]
		return
	}
	if ((rw_in_func != 0 || rw_cond > 0) && ld_allows_c_fallback(rw_mi)) || rw_in_ann > 0 {
		read := ld_unbound_read(nd.pos, fmt.aprintf("module '%s' has no attribute '%s'", ld_modules[target].name_text, intern_get(nd.b)))
		nodes[n] = nodes[read]
		return
	}
	fatal(nd.pos, "module '%s' has no attribute '%s'", ld_modules[target].name_text, intern_get(nd.b))
}

rw_expr :: proc(n: u32) {
	if n == 0 {
		return
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit:
		return
	case .Name:
		if rw_f.on {
			if t, is_alias := rw_f.alias[nd.a]; is_alias {
				rw_module_value(n, t)
				return
			}
			if m, renamed := rw_f.rename[nd.a]; renamed {
				nodes[n].a = m
				return
			}
		}
		if !rw_is_shadow(nd.a) {
			if nd.a == u32(Name_Id.Dunder_Name) && rw_mi > 0 {
				nodes[n] = Node{kind = .Str_Lit, pos = nd.pos, a = intern(ld_shown_name(rw_mi))}
				return
			}
			if nd.a == intern("__package__") && rw_mi > 0 {
				nodes[n] = Node{kind = .Str_Lit, pos = nd.pos, a = intern(ld_modules[rw_mi].pkg)}
				return
			}
			if nd.a == intern("__spec__") && rw_mi > 0 && !(nd.a in ld_modules[rw_mi].defined) {
				nodes[n] = Node{kind = .None_Lit, pos = nd.pos}
				return
			}
			if nd.a == intern("__doc__") && rw_mi > 0 && !(nd.a in ld_modules[rw_mi].defined) {
				if strip_docstrings {
					nodes[n] = Node{kind = .None_Lit, pos = nd.pos}
					return
				}
				stmts := list_get(nodes[ld_modules[rw_mi].root].a)
				if len(stmts) > 0 && nodes[stmts[0]].kind == .Expr_Stmt && nodes[nodes[stmts[0]].a].kind == .Str_Lit {
					doc_nd := nodes[nodes[stmts[0]].a]
					nodes[n] = Node{kind = .Str_Lit, pos = nd.pos, a = doc_nd.a, flags = doc_nd.flags}
				} else {
					nodes[n] = Node{kind = .None_Lit, pos = nd.pos}
				}
				return
			}
			if err_txt, is_lazy_err := ld_modules[rw_mi].lazy_err[nd.a]; is_lazy_err {
				read := ld_lazy_err_read(nd.pos, err_txt)
				nodes[n] = nodes[read]
				return
			}
			if t, is_alias := ld_modules[rw_mi].user_aliases[nd.a]; is_alias {
				rw_module_value(n, t)
				return
			}
			if m, ok := ld_modules[rw_mi].rename[nd.a]; ok {
				if rw_mi > 0 && !rw_f.on && !rw_bound_top[nd.a] && rw_is_builtin_name(nd.a) {
					return
				}
				nodes[n].a = m
				return
			}
			if ld_modules[rw_mi].unbound_imports[nd.a] && !(nd.a in ld_modules[rw_mi].exports) && !rw_is_builtin_name(nd.a) {
				read := ld_name_err_read(nd.pos, fmt.aprintf("name '%s' is not defined", intern_get(nd.a)))
				nodes[n] = nodes[read]
				return
			}
			if len(ld_modules[rw_mi].dyn_star_from) > 0 && !(nd.a in ld_modules[rw_mi].defined) && !rw_is_builtin_name(nd.a) && !strings.has_prefix(intern_get(nd.a), "__canopy_") {
				dmods := ld_modules[rw_mi].dyn_star_from
				sargs := make([dynamic]u32, 0, len(dmods) + 1, context.temp_allocator)
				for dm in dmods {
					mc := node_add(Node{kind = .Name, pos = nd.pos, a = intern("__canopy_mod")})
					rw_module_value(mc, dm)
					append(&sargs, mc)
				}
				append(&sargs, node_add(Node{kind = .Str_Lit, pos = nd.pos, a = nd.a}))
				callee := node_add(Node{kind = .Name, pos = nd.pos, a = intern("__canopy_star_get")})
				nodes[n] = Node{kind = .Call, pos = nd.pos, a = callee, b = list_add(sargs[:])}
				return
			}
		}
		return
	case .Unary:
		rw_expr(nd.a)
	case .Binary, .Bool_Op:
		rw_expr(nd.a)
		rw_expr(nd.b)
	case .Compare:
		rw_expr(nd.a)
		words := list_get(nd.b)
		for i := 1; i < len(words); i += 2 {
			rw_expr(words[i])
		}
	case .If_Exp:
		rw_expr(nd.a)
		rw_expr(nd.b)
		rw_expr(nd.c)
	case .Call:
		if rw_module_getattr(n) || rw_callee_unbound(n) {
			return
		}
		if rw_mi > 0 && nodes[nd.a].kind == .Name && nodes[nd.a].a == u32(Name_Id.Dunder_Import) &&
		   nd.c == 0 && !rw_is_shadow(nodes[nd.a].a) {
			iargs := list_get(nd.b)
			if len(iargs) == 1 && nodes[iargs[0]].kind == .Name &&
			   nodes[iargs[0]].a == u32(Name_Id.Dunder_Name) && !rw_is_shadow(nodes[iargs[0]].a) {
				top := rw_mi
				for ld_modules[top].parent > 0 {
					top = ld_modules[top].parent
				}
				rw_module_value(n, top)
				return
			}
		}
		if rw_mi > 0 && (ld_allows_c_fallback(rw_mi) || ld_modules[rw_mi].has_dyn_attrs) &&
		   nodes[nd.a].kind == .Name && len(list_get(nd.b)) == 0 && nd.c == 0 && !rw_is_shadow(nodes[nd.a].a) &&
		   (intern_get(nodes[nd.a].a) == "globals" || (!rw_f.on && (intern_get(nodes[nd.a].a) == "locals" || intern_get(nodes[nd.a].a) == "vars"))) {
			mod_call := node_add(Node{kind = .Name, pos = nd.pos, a = intern("__canopy_selfmod")})
			rw_module_value(mod_call, rw_mi)
			nodes[n] = Node{kind = .Attribute, pos = nd.pos, a = mod_call, b = intern("__dict__")}
			return
		}
		rw_expr(nd.a)
		for arg in list_get(nd.b) {
			rw_expr(arg)
		}
		kw := list_get(nd.c)
		for k := 0; k + 1 < len(kw); k += 2 {
			rw_expr(kw[k + 1])
		}
	case .List_Display, .Tuple_Display, .Set_Display:
		for item in list_get(nd.a) {
			rw_expr(item)
		}
	case .Dict_Display:
		words := list_get(nd.a)
		for i := 0; i + 1 < len(words); i += 2 {
			rw_expr(words[i])
			rw_expr(words[i + 1])
		}
	case .Subscript:
		if rw_mi > 0 && nodes[nd.a].kind == .Attribute && nodes[nodes[nd.a].a].kind == .Name &&
		   intern_get(nodes[nodes[nd.a].a].a) == "sys" && intern_get(nodes[nd.a].b) == "modules" &&
		   nodes[nd.b].kind == .Name && nodes[nd.b].a == u32(Name_Id.Dunder_Name) && !rw_is_shadow(nodes[nd.b].a) {
			rw_module_value(n, rw_mi)
			return
		}
		is_globals_call := nodes[nd.a].kind == .Call && nodes[nodes[nd.a].a].kind == .Name && intern_get(nodes[nodes[nd.a].a].a) == "globals" && len(list_get(nodes[nd.a].b)) == 0 && nodes[nd.a].c == 0
		if !is_globals_call || (rw_mi > 0 && (ld_allows_c_fallback(rw_mi) || ld_modules[rw_mi].has_dyn_attrs)) {
			rw_expr(nd.a)
		}
		rw_expr(nd.b)
	case .Slice:
		if nd.a != 0 { rw_expr(nd.a) }
		if nd.b != 0 { rw_expr(nd.b) }
		if nd.c != 0 { rw_expr(nd.c) }
	case .Attribute:
		if rw_mi > 0 && nodes[nd.a].kind == .Name && nodes[nd.a].a == intern("__spec__") && !rw_is_shadow(nodes[nd.a].a) && !(nodes[nd.a].a in ld_modules[rw_mi].defined) {
			attr := intern_get(nd.b)
			switch attr {
			case "parent":
				nodes[n] = Node{kind = .Str_Lit, pos = nd.pos, a = intern(ld_modules[rw_mi].pkg)}
				return
			case "name":
				nodes[n] = Node{kind = .Str_Lit, pos = nd.pos, a = intern(ld_shown_name(rw_mi))}
				return
			case "origin":
				if ld_modules[rw_mi].path != "" {
					nodes[n] = Node{kind = .Str_Lit, pos = nd.pos, a = intern(ld_modules[rw_mi].path)}
				} else {
					nodes[n] = Node{kind = .None_Lit, pos = nd.pos}
				}
				return
			case "submodule_search_locations":
				if ld_modules[rw_mi].is_package && ld_modules[rw_mi].dir != "" {
					nodes[n] = Node{kind = .List_Display, pos = nd.pos, a = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = nd.pos, a = intern(ld_modules[rw_mi].dir)})})}
				} else {
					nodes[n] = Node{kind = .None_Lit, pos = nd.pos}
				}
				return
			case "loader", "cached":
				nodes[n] = Node{kind = .None_Lit, pos = nd.pos}
				return
			case "has_location":
				nodes[n] = Node{kind = .Bool_Lit, pos = nd.pos, a = 1 if ld_modules[rw_mi].path != "" else 0}
				return
			}
		}
		if target, is_module := rw_module_ref(nd.a); is_module {
			is_meta := nd.b == u32(Name_Id.Dunder_Name) || nd.b == intern("__package__") || nd.b == intern("__file__") || nd.b == intern("__dict__")
			if !is_meta && rw_attr_unbound(target, nd.b) {
				read := ld_unbound_read(nd.pos, ld_attr_text(ld_modules[target], nd.b, true))
				nodes[n] = nodes[read]
				return
			}
			if !is_meta && rw_checked_attr(n, target, nd.b) {
				return
			}
			rw_module_attr(n, target)
			return
		}
		rw_expr(nd.a)
	case .Starred:
		rw_expr(nd.a)
	case .Walrus:
		rw_walrus(n)
	case .Super:
		rw_expr(nd.a)
		rw_expr(nd.b)
	case .List_Comp, .Gen_Exp:
		mark := len(rw_shadow)
		if nd.kind == .Gen_Exp {
			rw_deferred += 1
		}
		for cl in list_get(nd.b) {
			cf := nodes[cl]
			if rw_mi > 0 && !rw_f.on && ld_allows_c_fallback(rw_mi) && ld_is_globals_call(cf.b) {
				items := make([dynamic]u32, 0, len(ld_modules[rw_mi].export_order), context.temp_allocator)
				for exp_name in ld_modules[rw_mi].export_order {
					append(&items, node_add(Node{kind = .Str_Lit, pos = nodes[cf.b].pos, a = exp_name}))
				}
				nodes[cl].b = node_add(Node{kind = .Tuple_Display, pos = nodes[cf.b].pos, a = list_add(items[:]) if len(items) > 0 else 0})
			} else {
				rw_expr(cf.b)
			}
			if nodes[cf.a].kind == .Name {
				rw_push_shadow(nodes[cf.a].a)
			}
			for cond in list_get(cf.c) {
				rw_expr(cond)
			}
		}
		rw_expr(nd.a)
		resize(&rw_shadow, mark)
		if nd.kind == .Gen_Exp {
			rw_deferred -= 1
		}
	case .Lambda:
		params := list_get(nd.a)
		for k := 0; k + 2 < len(params); k += 3 {
			word := params[k + 1]
			if word != 0 && nodes[word].kind == .Param_Default {
				rw_expr(nodes[word].b)
			}
		}
		mark := len(rw_shadow)
		for k := 0; k + 2 < len(params); k += 3 {
			rw_push_shadow(params[k])
		}
		rw_deferred += 1
		rw_expr(nd.b)
		rw_deferred -= 1
		resize(&rw_shadow, mark)
	case .Param_Default:
		if nd.a != 0 { rw_expr(nd.a) }
		if nd.b != 0 { rw_expr(nd.b) }
	}
}

ld_raise_node :: proc(pos: u32, cls: string, text: string) -> u32 {
	callee := node_add(Node{kind = .Name, pos = pos, a = intern(cls)})
	msg := node_add(Node{kind = .Str_Lit, pos = pos, a = intern(text)})
	call := node_add(Node{kind = .Call, pos = pos, a = callee, b = list_add([]u32{msg})})
	return node_add(Node{kind = .Raise, pos = pos, a = call})
}

// `dest = src` and `dest = module.__getattr__('attr')` for the names an import copies
ld_site_assigns :: proc(stmt: u32, out: ^[dynamic]u32) {
	info := ld_stmt_info[stmt]
	pos := nodes[stmt].pos
	for pair in info.copies {
		target := node_add(Node{kind = .Name, pos = pos, a = pair[0]})
		value := node_add(Node{kind = .Name, pos = pos, a = pair[1]})
		append(out, node_add(Node{kind = .Assign, pos = pos, a = target, b = value}))
	}
	for c in info.calls {
		target := node_add(Node{kind = .Name, pos = pos, a = c[0]})
		callee := node_add(Node{kind = .Name, pos = pos, a = c[1]})
		arg := node_add(Node{kind = .Str_Lit, pos = pos, a = c[2]})
		call := node_add(Node{kind = .Call, pos = pos, a = callee, b = list_add([]u32{arg})})
		assign := node_add(Node{kind = .Assign, pos = pos, a = target, b = call})
		text := fmt.aprintf("cannot import name '%s'", intern_get(c[2]))
		if site, known := ld_sites[stmt]; known {
			for b in site.binds {
				if b.kind == .Attr && b.attr == c[2] {
					text = ld_missing_name_text(b.target, c[2])
					break
				}
			}
		}
		typ := node_add(Node{kind = .Name, pos = pos, a = intern("AttributeError")})
		handler := node_add(Node{kind = .Except_Handler, pos = pos, a = typ, c = list_add([]u32{ld_raise_node(pos, "ImportError", text)})})
		append(out, node_add(Node{kind = .Try, pos = pos, a = list_add([]u32{assign}), b = list_add([]u32{handler})}))
	}
	for g in info.mod_gets {
		target := node_add(Node{kind = .Name, pos = pos, a = g[0]})
		call := ld_sys_mod_getattr_expr(pos, g[1], g[2])
		assign := node_add(Node{kind = .Assign, pos = pos, a = target, b = call})
		text := fmt.aprintf("cannot import name '%s'", intern_get(g[2]))
		if site, known := ld_sites[stmt]; known {
			for b in site.binds {
				if b.kind == .Attr && b.attr == g[2] {
					text = ld_missing_name_text(b.target, g[2])
					break
				}
			}
		}
		typ := node_add(Node{kind = .Name, pos = pos, a = intern("AttributeError")})
		handler := node_add(Node{kind = .Except_Handler, pos = pos, a = typ, c = list_add([]u32{ld_raise_node(pos, "ImportError", text)})})
		append(out, node_add(Node{kind = .Try, pos = pos, a = list_add([]u32{assign}), b = list_add([]u32{handler})}))
	}
}

// A native import (math, sys, typing) of an import statement: a statement of its own, in place or at the start of the program.
ld_emit_native :: proc(site: ^Ld_Site, stmt: u32, b: Ld_Bind, out: ^[dynamic]u32, in_place: bool) {
	pos := nodes[stmt].pos
	text := intern_get(b.native)
	if b.attr == 0 && !b.star && native_module_known(text) && (rw_in_func != 0 || (b.name in ld_modules[site.mi].exports)) {
		alias_nm := intern(strings.concatenate({"__canopy_natmod_", text}))
		key := fmt.tprintf("%s|0|%d|false", text, alias_nm)
		if !ld_native_done[key] {
			ld_native_done[strings.clone(key)] = true
			append(&ld_native_pre, node_add(Node{kind = .Import, pos = 0, a = list_add([]u32{b.native, alias_nm})}))
		}
		dest := b.name
		if rw_in_func != 0 {
			if r, ok := rw_f.rename[b.name]; ok {
				dest = r
			}
		} else {
			if r := ld_modules[site.mi].rename[b.name]; r != 0 {
				dest = r
			}
		}
		append(out, node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = dest}), b = node_add(Node{kind = .Name, pos = pos, a = alias_nm})}))
		return
	}
	if (rw_dyn_body || rw_in_func != 0) && native_module_known(text) && b.attr != 0 && !b.star {
		alias_nm := intern(strings.concatenate({"__canopy_natmod_", text}))
		key := fmt.tprintf("%s|0|%d|false", text, alias_nm)
		if !ld_native_done[key] {
			ld_native_done[strings.clone(key)] = true
			append(&ld_native_pre, node_add(Node{kind = .Import, pos = 0, a = list_add([]u32{b.native, alias_nm})}))
		}
		dest: u32
		if rw_in_func != 0 {
			dest = b.name
			if r, ok := rw_f.rename[b.name]; ok {
				dest = r
			}
		} else {
			dest = ld_native_name(site.mi, b.name, false)
		}
		if b.from_star {
			attr_load := node_add(Node{kind = .Attribute, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = alias_nm}), b = b.attr, e = 2})
			append(out, node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = dest}), b = attr_load}))
			return
		}
		attr_load := node_add(Node{kind = .Attribute, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = alias_nm}), b = b.attr})
		assign := node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = dest}), b = attr_load})
		err_msg := fmt.aprintf("cannot import name '%s' from '%s' (unknown location)", intern_get(b.attr), text)
		raise_stmt := ld_raise_node(pos, "ImportError", err_msg)
		handler := node_add(Node{kind = .Except_Handler, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("AttributeError")}), c = list_add([]u32{raise_stmt})})
		append(out, node_add(Node{kind = .Try, pos = pos, a = list_add([]u32{assign}), b = list_add([]u32{handler})}))
		return
	}
	if text == "sys" && b.attr != 0 && !b.star && ld_allows_c_fallback(site.mi) {
		key := "sys|0|0|false"
		if !ld_native_done[key] {
			ld_native_done[strings.clone(key)] = true
			append(&ld_native_pre, node_add(Node{kind = .Import, pos = 0, a = list_add([]u32{b.native, 0})}))
		}
		dest := b.name
		if rw_in_func == 0 {
			if r := ld_modules[site.mi].rename[b.name]; r != 0 {
				dest = r
			} else {
				dest = ld_native_name(site.mi, b.name, false)
			}
		}
		attr_load := node_add(Node{kind = .Attribute, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("sys")}), b = b.attr})
		append(out, node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = dest}), b = attr_load}))
		return
	}
	word := b.alias
	if text == "sys" && b.alias != 0 && ld_allows_c_fallback(site.mi) {
		word = 0
	}
	if rw_in_func != 0 && (text == "math" || native_module_known(text)) && !b.star {
		if r, ok := rw_f.rename[b.name]; ok {
			word = r
		}
	} else if (text == "math" || native_module_known(text)) && (site.mi > 0 || !site.direct || !in_place) {
		word = ld_native_name(site.mi, b.name, site.direct && in_place)
	}
	node: u32
	if b.star {
		if native_module_known(text) {
			found_star := false
			for existing in ld_modules[site.mi].native_stars {
				if existing == b.native {
					found_star = true
					break
				}
			}
			if !found_star {
				append(&ld_modules[site.mi].native_stars, b.native)
			}
		}
		node = node_add(Node{kind = .Import_From, pos = pos, a = b.native, d = 1})
	} else if b.attr != 0 {
		node = node_add(Node{kind = .Import_From, pos = pos, a = b.native, c = list_add([]u32{b.attr, word}), d = 2 if b.from_star else 0})
	} else {
		node = node_add(Node{kind = .Import, pos = pos, a = list_add([]u32{b.native, word})})
	}
	if in_place {
		append(out, node)
		return
	}
	key := fmt.tprintf("%s|%d|%d|%v|%v", text, b.attr, word, b.star, b.from_star)
	if !ld_native_done[key] {
		ld_native_done[strings.clone(key)] = true
		append(&ld_native_pre, node)
	}
}

ld_is_ancestor :: proc(anc: int, mi: int) -> bool {
	for p := ld_modules[mi].parent; p >= 0; p = ld_modules[p].parent {
		if p == anc {
			return true
		}
	}
	return false
}

ld_pybridge_tmp_seq: int

// Emit AST statements for all .Pybridge binds of `site` (both module-level and function-level).
ld_emit_pybridge_binds :: proc(site: ^Ld_Site, pos: u32, out: ^[dynamic]u32, in_func: bool) {
	imp_nm := intern("__canopy_pybridge_import")
	from_nm := intern("__canopy_pybridge_from")
	cached_mod: u32 = 0
	cached_tmp: u32 = 0
	for b in site.binds {
		if b.kind != .Pybridge {
			continue
		}
		target_nm: u32 = 0
		if b.name != 0 {
			target_nm = b.name if in_func else ld_mangle(site.mi, b.name)
		}
		if b.attr == 0 {
			// `import pkg`, `import pkg as alias`, `import pkg.sub`, `import pkg.sub as alias`, or empty `from pkg import *`
			imp_call := node_add(Node{
				kind = .Call,
				pos  = pos,
				a    = node_add(Node{kind = .Name, pos = pos, a = imp_nm}),
				b    = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = pos, a = b.native})}),
			})
			if b.alias != 0 && target_nm != 0 {
				// `import pkg.sub`: load pkg.sub first, then bind top-level `pkg`.
				append(out, node_add(Node{kind = .Expr_Stmt, pos = pos, a = imp_call}))
				top_call := node_add(Node{
					kind = .Call,
					pos  = pos,
					a    = node_add(Node{kind = .Name, pos = pos, a = imp_nm}),
					b    = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = pos, a = b.alias})}),
				})
				append(out, node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = target_nm}), b = top_call}))
			} else if target_nm != 0 {
				append(out, node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = target_nm}), b = imp_call}))
			} else {
				append(out, node_add(Node{kind = .Expr_Stmt, pos = pos, a = imp_call}))
			}
		} else {
			// `from pkg[.sub] import attr [as bound]`
			if cached_mod != b.native {
				ld_pybridge_tmp_seq += 1
				cached_mod = b.native
				cached_tmp = intern(fmt.tprintf("__canopy_pb_%d", ld_pybridge_tmp_seq))
				imp_call := node_add(Node{
					kind = .Call,
					pos  = pos,
					a    = node_add(Node{kind = .Name, pos = pos, a = imp_nm}),
					b    = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = pos, a = b.native})}),
				})
				append(out, node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = cached_tmp}), b = imp_call}))
			}
			from_call := node_add(Node{
				kind = .Call,
				pos  = pos,
				a    = node_add(Node{kind = .Name, pos = pos, a = from_nm}),
				b    = list_add([]u32{
					node_add(Node{kind = .Name, pos = pos, a = cached_tmp}),
					node_add(Node{kind = .Str_Lit, pos = pos, a = b.native}),
					node_add(Node{kind = .Str_Lit, pos = pos, a = b.attr}),
				}),
			})
			append(out, node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = target_nm}), b = from_call}))
		}
	}
}

// An import statement at module level (flat depth `depth`): run the modules it loads (in place, or through their init function: ld_visit_module), then bind
// what it names. A module that is already being expanded is partly run: the import binds what the module has bound so far (CPython's partial module).
rw_site :: proc(n: u32, out: ^[dynamic]u32, depth: int) {
	site, known := ld_sites[n]
	if !known {
		if bnames, is_dead_lazy := ld_dead_lazy_stmts[n]; is_dead_lazy {
			pos := nodes[n].pos
			for nm in bnames {
				lhs := node_add(Node{kind = .Name, pos = pos, a = rw_rename_name(nm)})
				ann := node_add(Node{kind = .Name, pos = pos, a = intern("object")})
				rhs := node_add(Node{kind = .None_Lit, pos = pos})
				append(out, node_add(Node{kind = .Ann_Assign, pos = pos, a = lhs, b = ann, c = rhs}))
			}
		}
		return
	}
	pos := nodes[n].pos
	if .Lazy in nodes[n].flags {
		// PEP 810: a lazy import runs the module at the first use of the name. A module whose body has no import-time effect (ld_inert) is hoisted
		// to the start of the program anyway, so running it early cannot be seen; any other module would have to run later than the statement.
		for t in site.chain {
			if !ld_inert(t) && !(ld_in_lib(ld_modules[rw_mi].path) && ld_in_lib(ld_modules[t].path)) {
				fatal(pos, "lazy import of '%s' is not supported yet: the body of that module has an import-time effect, so it would have to run at the first use of the name and not at the import statement (docs/GAPS.md, F12)", ld_modules[t].name_text)
			}
		}
	}
	for t in site.chain {
		ld_visit_module(t, out, depth, pos)
	}
	for b in site.binds {
		if b.kind != .Attr {
			continue
		}
		rec := ld_modules[b.target]
		run_time_order := rec.dyn || rw_dyn_body || ld_modules[rw_mi].dyn
		seen := make(map[int]bool, 8, context.temp_allocator)
		if b.target != rw_mi && run_time_order && ld_reaches(b.target, rw_mi, &seen) {
			if exp, found := rec.exports[b.attr]; found && exp.kind == .Global && rec.dyn && ld_in_cycle(b.target) {
				append(out, ld_import_check(pos, b.target, b.attr, ld_partial_text(rec, b.attr)))
				continue
			}
			if ld_allows_c_fallback(rw_mi) && ld_allows_c_fallback(b.target) {
				continue
			}
			fatal(pos, "'from %s import %s' is in a cycle of imports that includes a module whose body runs at the first import that executes (an import inside a function, an if, a loop or an except block): which module of the cycle is partly run when this statement runs is only known at run time, and canopy keeps the run-time record of what a module has bound only for the variables of a module that itself runs at the first import that executes", rec.name_text, intern_get(b.attr))
		}
		if exp, found := rec.exports[b.attr]; found && rec.expanding && exp.order > rec.progress {
			if run_time_order {
				if ld_allows_c_fallback(rw_mi) && ld_allows_c_fallback(b.target) {
					continue
				}
				fatal(pos, "'from %s import %s' runs while '%s' is partly run, and where the body of this module runs is decided at run time: canopy cannot tell whether '%s' is already bound", rec.name_text, intern_get(b.attr), rec.name_text, intern_get(b.attr))
			}
			ld_declare_copies(n, out)
			append(out, ld_raise_node(pos, "ImportError", ld_partial_text(rec, b.attr)))
			return
		}
	}
	ld_site_assigns(n, out)
	for b in site.binds {
		if b.kind == .Star && ld_modules[b.target].has_dyn_attrs && rw_mi > 0 {
			dst := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("__canopy_mkmod")}), b = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = pos, a = intern(ld_shown_name(rw_mi))})})})
			src := node_add(Node{kind = .Name, pos = pos, a = intern("__canopy_mod")})
			rw_module_value(src, b.target)
			call := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("__canopy_mod_star")}), b = list_add([]u32{dst, src})})
			append(out, node_add(Node{kind = .Expr_Stmt, pos = pos, a = call}))
			continue
		}
	}
	for b in site.binds {
		if b.kind == .Native {
			in_place := !rw_dyn_body && ((depth == 0 && site.direct) || (native_module_known(intern_get(b.native)) && (b.attr != 0 || b.star)))
			ld_emit_native(site, n, b, out, in_place)
		}
	}
	ld_emit_pybridge_binds(site, pos, out, false)
	if site.err_class != "" && !site.lazy_deferred {
		append(out, ld_raise_node(pos, site.err_class, site.err_text))
	}
}

// An import statement inside a function: the names are local to the function (rw_f_collect built the scope); a copied
// global or `__getattr__` result is a local assignment; the module bodies were run elsewhere.
rw_func_site :: proc(n: u32, out: ^[dynamic]u32) {
	site, known := ld_sites[n]
	if !known {
		return
	}
	pos := nodes[n].pos
	for t in site.chain {
		ld_visit_module_func(t, out, pos)
	}
	for b in site.binds {
		if b.kind == .Attr {
			if _, found := ld_modules[b.target].exports[b.attr]; !found {
				_, has_getattr := ld_modules[b.target].exports[intern("__getattr__")]
				if !has_getattr && !ld_modules[b.target].self_replaced && !ld_modules[b.target].has_dyn_attrs {
					append(out, ld_raise_node(pos, "ImportError", ld_missing_name_text(b.target, b.attr)))
					return
				}
			}
		}
	}
	for b in site.binds {
		switch b.kind {
		case .Attr:
			exp, found := ld_modules[b.target].exports[b.attr]
			if found {
				if exp.kind == .Global {
					if rw_attr_check(b.target, b.attr) {
						append(out, ld_import_check(pos, b.target, b.attr, ld_partial_text(ld_modules[b.target], b.attr)))
					}
					target := node_add(Node{kind = .Name, pos = pos, a = b.name})
					value := node_add(Node{kind = .Name, pos = pos, a = exp.mangled})
					append(out, node_add(Node{kind = .Assign, pos = pos, a = target, b = value}))
				}
			} else if getattr_exp, has_getattr := ld_modules[b.target].exports[intern("__getattr__")]; has_getattr {
				target := node_add(Node{kind = .Name, pos = pos, a = b.name})
				callee := node_add(Node{kind = .Name, pos = pos, a = getattr_exp.mangled})
				arg := node_add(Node{kind = .Str_Lit, pos = pos, a = b.attr})
				call := node_add(Node{kind = .Call, pos = pos, a = callee, b = list_add([]u32{arg})})
				assign := node_add(Node{kind = .Assign, pos = pos, a = target, b = call})
				typ := node_add(Node{kind = .Name, pos = pos, a = intern("AttributeError")})
				handler := node_add(Node{kind = .Except_Handler, pos = pos, a = typ, c = list_add([]u32{ld_raise_node(pos, "ImportError", ld_missing_name_text(b.target, b.attr))})})
				append(out, node_add(Node{kind = .Try, pos = pos, a = list_add([]u32{assign}), b = list_add([]u32{handler})}))
			} else {
				target := node_add(Node{kind = .Name, pos = pos, a = b.name})
				call := ld_sys_mod_getattr_expr(pos, intern(ld_shown_name(b.target)), b.attr)
				assign := node_add(Node{kind = .Assign, pos = pos, a = target, b = call})
				typ := node_add(Node{kind = .Name, pos = pos, a = intern("AttributeError")})
				handler := node_add(Node{kind = .Except_Handler, pos = pos, a = typ, c = list_add([]u32{ld_raise_node(pos, "ImportError", ld_missing_name_text(b.target, b.attr))})})
				append(out, node_add(Node{kind = .Try, pos = pos, a = list_add([]u32{assign}), b = list_add([]u32{handler})}))
			}
		case .Native:
			ld_emit_native(site, n, b, out, false)
		case .Alias, .Star, .Pybridge:
		}
	}
	ld_emit_pybridge_binds(site, pos, out, true)
	if site.err_class != "" {
		for name in site.unbound {
			// the names the import would bind are declared (None) so that the rest of the function compiles; the raise below ends the path
			append(out, node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = name}), b = node_add(Node{kind = .None_Lit, pos = pos})}))
		}
		append(out, ld_raise_node(pos, site.err_class, site.err_text))
		rw_dead = true
	}
}

// The names the import statements in a function body bind, for that function only.
rw_f_collect :: proc(ref: u32) {
	for s in list_get(ref) {
		nd := nodes[s]
		#partial switch nd.kind {
		case .Import, .Import_From:
			rw_f_bind(s)
		case .If:
			rw_f_collect(nd.b)
			rw_f_collect(nd.c)
		case .While:
			rw_f_collect(nd.b)
		case .For:
			rw_f_collect(nd.c)
		case .Try:
			rw_f_collect(nd.a)
			for h in list_get(nd.b) {
				rw_f_collect(nodes[h].c)
			}
			rw_f_collect(nd.c)
			rw_f_collect(nd.d)
		}
	}
}

// Is `name` a parameter of the function whose body is being rewritten? `import m as p` / `from m import a as p` then assign the
// parameter itself (a plain local), because renaming it to a hidden alias would break every read of the parameter.
rw_f_has_param :: proc(name: u32) -> bool {
	if rw_in_func == 0 {
		return false
	}
	params := list_get(nodes[rw_in_func].b)
	for k := 0; k + 2 < len(params); k += 3 {
		if params[k] == name {
			return true
		}
	}
	return false
}

rw_f_bind :: proc(stmt: u32) {
	site, known := ld_sites[stmt]
	if !known {
		return
	}
	for b in site.binds {
		switch b.kind {
		case .Alias:
			rw_f.alias[b.name] = b.target
		case .Attr:
			exp, found := ld_modules[b.target].exports[b.attr]
			if found && (exp.kind == .Func || exp.kind == .Class || exp.kind == .Imported) {
				rw_f.rename[b.name] = exp.mangled
			} else {
				rw_push_shadow(b.name)
			}
		case .Native:
			if intern_get(b.native) == "sys" && !b.star && ld_allows_c_fallback(site.mi) {
				if b.attr != 0 {
					rw_push_shadow(b.name)
				} else if b.alias != 0 {
					rw_f.rename[b.name] = intern("sys")
				}
			} else if (intern_get(b.native) == "math" || native_module_known(intern_get(b.native))) && !b.star && !rw_f_has_param(b.name) {
				leaf := b.attr if b.attr != 0 else b.name
				rw_f.rename[b.name] = intern(fmt.tprintf("__canopy_fnat_%d_%s_%s", site.mi, intern_get(b.native), intern_get(leaf)))
			}
		case .Star:
			fatal(nodes[stmt].pos, "import * only allowed at module level")
		case .Pybridge:
			if b.name != 0 {
				rw_push_shadow(b.name)
			}
		}
	}
}

// Definitions of a module lifted out of a block must not depend on anything the module body computes before them.
ld_const_expr :: proc(n: u32) -> bool {
	if n == 0 {
		return true
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit:
		return true
	case .Name:
		return name_is_hidden_default(nd.a) || nd.a == intern("Ellipsis")
	case .Unary:
		return ld_const_expr(nd.a)
	case .Tuple_Display:
		for item in list_get(nd.a) {
			if !ld_const_expr(item) {
				return false
			}
		}
		return true
	}
	return false
}

ld_const_defaults :: proc(ref: u32) -> bool {
	params := list_get(ref)
	for k := 0; k + 2 < len(params); k += 3 {
		_, default := param_split(params[k + 1])
		if !ld_const_expr(default) {
			return false
		}
	}
	return true
}

ld_check_hoistable :: proc(n: u32) {
	nd := nodes[n]
	why := "its default values are not constants"
	if nd.kind == .Func_Def {
		if ld_const_defaults(nd.b) {
			return
		}
	} else {
		why = "its body is not only methods and constants"
		ok := true
		for s in list_get(nd.b) {
			sd := nodes[s]
			#partial switch sd.kind {
			case .Pass:
			case .Func_Def:
				if !ld_const_defaults(sd.b) {
					ok = false
				}
			case .Expr_Stmt:
				if nodes[sd.a].kind != .Str_Lit && nodes[sd.a].kind != .Ellipsis_Lit && !(nodes[sd.a].kind == .Name && nodes[sd.a].a == intern("Ellipsis")) {
					ok = false
				}
			case .Assign:
				if !ld_const_expr(sd.b) {
					ok = false
				}
			case .Ann_Assign:
				if !ld_const_expr(sd.c) {
					ok = false
				}
			case:
				ok = false
			}
		}
		if ok {
			return
		}
	}
	fatal(nd.pos, "'%s' is defined in a module that is imported inside a block (an if, try, loop, function or except) or from such a module: canopy lifts its definitions in front of the block, before the module body runs, and cannot do that because %s", intern_get(nd.a), why)
}

ld_redef_counter: int

rw_emit_def :: proc(n: u32, out: ^[dynamic]u32, depth: int, hoist: bool) {
	if hoist && depth > 0 {
		if rw_dyn_body && nodes[n].kind == .Func_Def {
			mangled := nodes[n].a
			orig := mangled
			if d, ok := ld_display_names[mangled]; ok {
				orig = d
			}
			if exp, found := ld_modules[rw_mi].exports[orig]; found && exp.kind == .Global {
				hidden := intern(fmt.tprintf("__canopy_redef%d_%s", ld_redef_counter, intern_get(mangled)))
				ld_redef_counter += 1
				ld_display_names[hidden] = orig
				nodes[n].a = hidden
				ld_check_hoistable(n)
				append(&ld_pre, n)
				pos := nodes[n].pos
				assign := node_add(Node{
					kind = .Assign,
					pos  = pos,
					a    = node_add(Node{kind = .Name, pos = pos, a = mangled, flags = {.Global_Target}}),
					b    = node_add(Node{kind = .Name, pos = pos, a = hidden}),
				})
				append(out, assign)
				return
			}
		}
		ld_check_hoistable(n)
		append(&ld_pre, n)
		return
	}
	append(out, n)
}

// Set by a function-level import that raises ImportError when it runs: the rest of the statement list that holds it is dead code, and is dropped.
rw_dead: bool

rw_block :: proc(ref: u32, depth: int) -> u32 {
	tmp := make([dynamic]u32, 0, 4, context.temp_allocator)
	sync_mod := rw_mi > 0 && rw_in_func == 0 && (ld_modules[rw_mi].self_replaced || ld_modules[rw_mi].has_dyn_attrs)
	for s in list_get(ref) {
		sync_items: [dynamic]Ld_Sync_Item
		sync_pos: u32
		if sync_mod {
			sync_items = make([dynamic]Ld_Sync_Item, 0, 2, context.temp_allocator)
			ld_collect_sync_items(rw_mi, s, &sync_items)
			sync_pos = nodes[s].pos
		}
		rw_stmt(s, false, &tmp, depth, false)
		if len(sync_items) > 0 && !rw_dead {
			ld_emit_sync_items(rw_mi, sync_pos, sync_items[:], &tmp)
		}
		if rw_dead {
			rw_dead = false
			break
		}
	}
	return list_add(tmp[:])
}

// The statements of a list that takes the place of a statement (an `if __name__ == "__main__"` that is decided)
rw_list :: proc(ref: u32, out: ^[dynamic]u32, depth: int, hoist: bool) {
	sync_mod := rw_mi > 0 && rw_in_func == 0 && (ld_modules[rw_mi].self_replaced || ld_modules[rw_mi].has_dyn_attrs)
	for s in list_get(ref) {
		sync_items: [dynamic]Ld_Sync_Item
		sync_pos: u32
		if sync_mod {
			sync_items = make([dynamic]Ld_Sync_Item, 0, 2, context.temp_allocator)
			ld_collect_sync_items(rw_mi, s, &sync_items)
			sync_pos = nodes[s].pos
		}
		if depth == 0 && rw_in_func == 0 {
			ld_rw_top(s, out, 0)
		} else {
			rw_stmt(s, false, out, depth, hoist)
		}
		if len(sync_items) > 0 && !rw_dead {
			ld_emit_sync_items(rw_mi, sync_pos, sync_items[:], out)
		}
		if rw_dead {
			rw_dead = false
			break
		}
	}
}

// The body of a function: names assigned by an import are local; a function the program cannot reach is replaced by a
// raise when it imports anything (its imports were not resolved, so its names could not be).
rw_func_body :: proc(n: u32) {
	nd := nodes[n]
	if ld_has_import(nd.c) {
		idx, known := ld_func_index[n]
		if !known || !ld_funcs[idx].scanned {
			nodes[n].c = list_add([]u32{ld_raise_node(nd.pos, "AssertionError", "canopy: this function cannot be reached")})
			return
		}
	}
	mark := len(rw_shadow)
	params := list_get(nd.b)
	for k := 0; k + 2 < len(params); k += 3 {
		rw_push_shadow(params[k])
	}
	loc := make([dynamic]u32, 0, 8, context.temp_allocator)
	for s in list_get(nd.c) {
		rw_collect_locals(s, &loc)
	}
	for nm in loc {
		rw_push_shadow(nm)
	}
	saved_f := rw_f
	saved_func := rw_in_func
	rw_f = Rw_Fscope{on = true, alias = make(map[u32]int), rename = make(map[u32]u32)}
	rw_in_func = n
	rw_f_collect(nd.c)
	nodes[n].c = rw_block(nd.c, 1)
	rw_prune_class_dict(n)
	rw_f = saved_f
	rw_in_func = saved_func
	resize(&rw_shadow, mark)
}

// A Lib module that assigns its own `__name__` at module level to a string (`__name__ = "collections.abc"`): the module's `__name__` reads from then on
// give that text; the module keeps its import name for everything else. The statement is decided here and becomes `pass`.
rw_module_name_assign :: proc(s: u32) -> bool {
	nd := nodes[s]
	if rw_mi <= 0 || rw_f.on || rw_cond != 0 || len(list_get(nd.c)) != 0 || !ld_in_lib(ld_modules[rw_mi].path) {
		return false
	}
	if nodes[nd.a].kind != .Name || nodes[nd.a].a != u32(Name_Id.Dunder_Name) || nodes[nd.b].kind != .Str_Lit {
		return false
	}
	ld_modules[rw_mi].shown_name = intern_get(nodes[nd.b].a)
	return true
}

ld_shown_name :: proc(mi: int) -> string {
	if ld_modules[mi].shown_name != "" {
		return ld_modules[mi].shown_name
	}
	return ld_modules[mi].name_text
}

// A Lib module's `x = globals().pop("N")` at module level (_collections_abc.py: `_deprecated_ByteString = globals().pop("ByteString")`) is `x = N` followed by
// `del N`: the value becomes the Name N and the Name that the `del` removes is returned (0 when the statement is something else).
rw_globals_pop :: proc(s: u32) -> u32 {
	nd := nodes[s]
	if rw_mi <= 0 || rw_f.on || rw_cond != 0 || len(list_get(nd.c)) != 0 || !ld_in_lib(ld_modules[rw_mi].path) || nodes[nd.a].kind != .Name {
		return 0
	}
	call := nodes[nd.b]
	if call.kind != .Call || call.c != 0 || len(list_get(call.b)) != 1 || nodes[call.a].kind != .Attribute || intern_get(nodes[call.a].b) != "pop" {
		return 0
	}
	obj := nodes[nodes[call.a].a]
	if obj.kind != .Call || len(list_get(obj.b)) != 0 || obj.c != 0 || nodes[obj.a].kind != .Name || intern_get(nodes[obj.a].a) != "globals" {
		return 0
	}
	key := nodes[list_get(call.b)[0]]
	if key.kind != .Str_Lit {
		return 0
	}
	nodes[s].b = node_add(Node{kind = .Name, pos = key.pos, a = key.a})
	return node_add(Node{kind = .Name, pos = key.pos, a = key.a})
}

rw_assign_target :: proc(t: u32) {
	nd := nodes[t]
	if nd.kind == .Name {
		if rw_f.on {
			if _, is_alias := rw_f.alias[nd.a]; is_alias {
				return
			}
			if m, renamed := rw_f.rename[nd.a]; renamed {
				nodes[t].a = m
				return
			}
		}
		if !rw_is_shadow(nd.a) {
			if rw_mi > 0 && !rw_f.on {
				rw_bound_top[nd.a] = true
			}
			if _, is_alias := ld_modules[rw_mi].user_aliases[nd.a]; is_alias {
				if m, ok := ld_modules[rw_mi].rename[nd.a]; ok {
					nodes[t].a = m
				}
				return
			}
			if m, ok := ld_modules[rw_mi].rename[nd.a]; ok {
				nodes[t].a = m
			}
			return
		}
		return
	}
	if nd.kind == .Subscript {
		is_globals_call := nodes[nd.a].kind == .Call && nodes[nodes[nd.a].a].kind == .Name && intern_get(nodes[nodes[nd.a].a].a) == "globals" && len(list_get(nodes[nd.a].b)) == 0 && nodes[nd.a].c == 0
		if !is_globals_call || (rw_mi > 0 && (ld_allows_c_fallback(rw_mi) || ld_modules[rw_mi].has_dyn_attrs)) {
			rw_expr(nd.a)
		}
		rw_expr(nd.b)
		return
	}
	if nd.kind == .Tuple_Display || nd.kind == .List_Display {
		for item in list_get(nd.a) {
			rw_assign_target(item)
		}
		return
	}
	if nd.kind == .Starred {
		rw_assign_target(nd.a)
		return
	}
	if nd.kind == .Attribute {
		if target, is_module := rw_module_ref(nd.a); is_module {
			if exp, found := ld_modules[target].exports[nd.b]; found {
				if exp.kind == .Global {
					flags := Node_Flags{.Global_Target} if rw_in_func != 0 else {}
					nodes[t] = Node{kind = .Name, pos = nd.pos, a = exp.mangled, flags = flags}
					return
				}
			} else {
				ld_modules[target].dyn_attrs[nd.b] = true
				mod_call := node_add(Node{kind = .Name, pos = nd.pos, a = intern("__canopy_mod")})
				rw_module_value(mod_call, target)
				nodes[t] = Node{kind = .Attribute, pos = nd.pos, a = mod_call, b = nd.b}
				return
			}
		}
	}
	rw_expr(t)
}

rw_stmt :: proc(n: u32, in_class: bool, out: ^[dynamic]u32, depth: int, hoist: bool) {
	if n == 0 {
		return
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Pass, .Break, .Continue:
		append(out, n)
	case .Expr_Stmt:
		rw_expr(nd.a)
		append(out, n)
	case .Assign:
		del_name := rw_globals_pop(n)
		nd = nodes[n]
		if rw_module_name_assign(n) {
			append(out, node_add(Node{kind = .Pass, pos = nd.pos}))
			return
		}
		rw_expr(nd.b)
		rw_assign_target(nd.a)
		for t in list_get(nd.c) {
			rw_assign_target(t)
		}
		append(out, n)
		if del_name != 0 {
			rw_expr(del_name)
			append(out, node_add(Node{kind = .Del, pos = nd.pos, a = list_add([]u32{del_name})}))
		}
	case .Ann_Assign:
		rw_in_ann += 1
		rw_expr(nd.b)
		rw_in_ann -= 1
		if nd.c != 0 {
			rw_expr(nd.c)
		}
		if !in_class {
			if nd.c != 0 {
				rw_assign_target(nd.a)
			} else {
				rw_expr(nd.a)
			}
		}
		append(out, n)
	case .Aug_Assign:
		rw_assign_target(nd.a)
		rw_expr(nd.b)
		append(out, n)
	case .If:
		switch ld_main_guard(rw_mi, nd.a) {
		case 1:
			rw_list(nd.c, out, depth, hoist)
		case 2:
			rw_list(nd.b, out, depth, hoist)
		case:
			rw_expr(nd.a)
			rw_cond += 1
			nodes[n].b = rw_block(nd.b, depth + 1)
			nodes[n].c = rw_block(nd.c, depth + 1)
			rw_cond -= 1
			append(out, n)
		}
	case .While:
		rw_expr(nd.a)
		rw_cond += 1
		nodes[n].b = rw_block(nd.b, depth + 1)
		rw_cond -= 1
		append(out, n)
	case .For:
		rw_expr(nd.b)
		rw_assign_target(nd.a)
		rw_cond += 1
		nodes[n].c = rw_block(nd.c, depth + 1)
		rw_cond -= 1
		append(out, n)
	case .Return:
		if nd.a != 0 {
			rw_expr(nd.a)
		}
		append(out, n)
	case .Raise:
		rw_expr(nd.a)
		rw_expr(nd.b)
		append(out, n)
	case .Try:
		nodes[n].a = rw_block(nd.a, depth + 1)
		rw_cond += 1
		for h in list_get(nd.b) {
			rw_expr(nodes[h].a)
			nodes[h].c = rw_block(nodes[h].c, depth + 1)
		}
		nodes[n].c = rw_block(nd.c, depth + 1)
		nodes[n].d = rw_block(nd.d, depth + 1)
		rw_cond -= 1
		append(out, n)
	case .Assert:
		rw_expr(nd.a)
		if nd.b != 0 {
			rw_expr(nd.b)
		}
		append(out, n)
	case .Del:
		kept := make([dynamic]u32, 0, 4, context.temp_allocator)
		for t in list_get(nd.a) {
			if nodes[t].kind == .Name && !rw_is_shadow(nodes[t].a) {
				nm := nodes[t].a
				if rw_f.on {
					if _, is_alias := rw_f.alias[nm]; is_alias {
						continue
					}
				} else {
					if _, is_alias := ld_modules[rw_mi].user_aliases[nm]; is_alias {
						continue
					}
				}
			}
			rw_expr(t)
			append(&kept, t)
		}
		if len(kept) > 0 {
			nodes[n].a = list_add(kept[:])
			append(out, n)
		}
	case .Import, .Import_From:
		if in_class {
			fatal(nd.pos, "an import inside a class body is not supported")
		}
		if rw_in_func != 0 {
			rw_func_site(n, out)
		} else {
			rw_site(n, out, depth)
		}
	case .Func_Def:
		orig_fn := nd.a
		if !in_class {
			nodes[n].a = rw_rename_name(nd.a)
		}
		params := list_get(nd.b)
		for k := 0; k + 2 < len(params); k += 3 {
			word := params[k + 1]
			if word != 0 {
				if nodes[word].kind == .Param_Default {
					if nodes[word].a != 0 {
						rw_in_ann += 1
						rw_expr(nodes[word].a)
						rw_in_ann -= 1
					}
					if nodes[word].b != 0 { rw_expr(nodes[word].b) }
				} else {
					rw_in_ann += 1
					rw_expr(word)
					rw_in_ann -= 1
				}
			}
		}
		if nd.d != 0 {
			rw_in_ann += 1
			rw_expr(nd.d)
			rw_in_ann -= 1
		}
		if !in_class && rw_mi > 0 && !rw_f.on {
			rw_bound_top[orig_fn] = true
		}
		rw_func_body(n)
		rw_emit_def(n, out, depth, hoist)
	case .Class_Def:
		orig_cls := nd.a
		if !in_class {
			nodes[n].a = rw_rename_name(nd.a)
		}
		for b in list_get(nd.e) {
			rw_expr(b)
		}
		if !in_class && rw_mi > 0 && !rw_f.on {
			rw_bound_top[orig_cls] = true
		}
		tmp := make([dynamic]u32, 0, 8, context.temp_allocator)
		for s in list_get(nd.b) {
			rw_stmt(s, true, &tmp, depth + 1, false)
		}
		nodes[n].b = list_add(tmp[:])
		rw_emit_def(n, out, depth, hoist)
	case:
		append(out, n)
	}
}

ld_rw_top :: proc(stmt: u32, out: ^[dynamic]u32, depth: int) {
	if depth > 0 {
		rw_stmt(stmt, false, out, depth, true)
		return
	}
	mark := len(ld_pre)
	tmp := make([dynamic]u32, 0, 4, context.temp_allocator)
	rw_stmt(stmt, false, &tmp, 0, false)
	append(out, ..ld_pre[mark:])
	resize(&ld_pre, mark)
	append(out, ..tmp[:])
}

// Live-sync top-level bindings into sys.modules[__name__].__dict__ during init of a self_replaced module
// (e.g. pygments.lexers which copies sys.modules[__name__].__dict__ into a custom _automodule mid-init).
Ld_Sync_Item :: struct {
	attr:    u32, // attribute name in sys.modules[__name__].__dict__
	mangled: u32, // mangled global variable name (if != 0)
	native:  u32, // native module name for `import <nat>` (if != 0)
	mod_idx: int, // loaded pure-Python module index for `import <mod>` (if >= 0)
}

ld_collect_sync_items :: proc(mi: int, stmt: u32, items: ^[dynamic]Ld_Sync_Item) {
	if !ld_modules[mi].self_replaced && !(mi > 0 && ld_modules[mi].has_dyn_attrs) {
		return
	}
	sn := nodes[stmt]
	#partial switch sn.kind {
	case .Func_Def, .Class_Def:
		if ren, ok := ld_modules[mi].rename[sn.a]; ok {
			append(items, Ld_Sync_Item{attr = sn.a, mangled = ren, mod_idx = -1})
		}
	case .Assign:
		names := make([dynamic]u32, 0, 4, context.temp_allocator)
		rw_target_names(sn.a, &names)
		for t in list_get(sn.c) {
			rw_target_names(t, &names)
		}
		for nm in names {
			if nm == u32(Name_Id.Dunder_Name) {
				continue
			}
			if ren, ok := ld_modules[mi].rename[nm]; ok {
				append(items, Ld_Sync_Item{attr = nm, mangled = ren, mod_idx = -1})
			}
		}
	case .Ann_Assign:
		if sn.c != 0 {
			names := make([dynamic]u32, 0, 2, context.temp_allocator)
			rw_target_names(sn.a, &names)
			for nm in names {
				if nm == u32(Name_Id.Dunder_Name) {
					continue
				}
				if ren, ok := ld_modules[mi].rename[nm]; ok {
					append(items, Ld_Sync_Item{attr = nm, mangled = ren, mod_idx = -1})
				}
			}
		}
	case .Import, .Import_From:
		if site, known := ld_sites[stmt]; known {
			for b in site.binds {
				if (b.name == 0 && b.kind != .Star) || b.name == u32(Name_Id.Dunder_Name) {
					continue
				}
				switch b.kind {
				case .Native:
					if b.star {
						continue
					}
					if b.attr == 0 {
						append(items, Ld_Sync_Item{attr = b.name, native = b.native, mod_idx = -1})
					} else if ren, ok := ld_modules[mi].rename[b.name]; ok {
						append(items, Ld_Sync_Item{attr = b.name, mangled = ren, mod_idx = -1})
					}
				case .Alias:
					if b.target > 0 {
						append(items, Ld_Sync_Item{attr = b.name, mod_idx = b.target})
					}
				case .Attr:
					if ren, ok := ld_modules[mi].rename[b.name]; ok {
						append(items, Ld_Sync_Item{attr = b.name, mangled = ren, mod_idx = -1})
					}
				case .Pybridge:
					if ren, ok := ld_modules[mi].rename[b.name]; ok {
						append(items, Ld_Sync_Item{attr = b.name, mangled = ren, mod_idx = -1})
					}
				case .Star:
					if !ld_modules[b.target].has_dyn_attrs {
						for nm in ld_star_names(b.target, sn.pos) {
							if ren, ok := ld_modules[mi].rename[nm]; ok {
								append(items, Ld_Sync_Item{attr = nm, mangled = ren, mod_idx = -1})
							} else if exp, found := ld_modules[b.target].exports[nm]; found && exp.mangled != 0 {
								// read straight from the global of the module the name came from (the importer has no copy of its own)
								append(items, Ld_Sync_Item{attr = nm, mangled = exp.mangled, mod_idx = -1})
							}
						}
					}
				}
			}
		}
	}
}

ld_emit_sync_items :: proc(mi: int, pos: u32, items: []Ld_Sync_Item, out: ^[dynamic]u32) {
	if len(items) == 0 {
		return
	}
	shown := intern(ld_shown_name(mi))
	mk_nm := intern("__canopy_mkmod")
	sa_nm := intern("__canopy_mod_set")
	for item in items {
		val: u32 = 0
		if item.mangled != 0 {
			val = node_add(Node{kind = .Name, pos = pos, a = item.mangled})
		} else if item.native != 0 {
			ntext := intern_get(item.native)
			if ntext == "sys" {
				val = node_add(Node{kind = .Name, pos = pos, a = ld_ensure_sys_natmod()})
			} else if !native_module_known(ntext) {
				continue
			} else {
				alias_nm := intern(strings.concatenate({"__canopy_natmod_", ntext}))
				key := fmt.tprintf("%s|0|%d|false", ntext, alias_nm)
				if !ld_native_done[key] {
					ld_native_done[strings.clone(key)] = true
					append(&ld_native_pre, node_add(Node{kind = .Import, pos = 0, a = list_add([]u32{item.native, alias_nm})}))
				}
				val = node_add(Node{kind = .Name, pos = pos, a = alias_nm})
			}
		} else if item.mod_idx > 0 {
			val = node_add(Node{kind = .Name, pos = pos, a = intern("__canopy_mod")})
			rw_module_value(val, item.mod_idx)
		}
		if val == 0 {
			continue
		}
		mk := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = mk_nm}), b = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = pos, a = shown})})})
		sa := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = sa_nm}), b = list_add([]u32{mk, node_add(Node{kind = .Str_Lit, pos = pos, a = item.attr}), val})})
		append(out, node_add(Node{kind = .Expr_Stmt, pos = pos, a = sa}))
	}
}

ld_emit_self_replaced_meta :: proc(mi: int, out: ^[dynamic]u32) {
	if !ld_modules[mi].self_replaced && !(mi > 0 && ld_modules[mi].has_dyn_attrs) {
		return
	}
	rec := ld_modules[mi]
	pos := nodes[rec.root].pos
	shown := intern(ld_shown_name(mi))
	mk_nm := intern("__canopy_mkmod")
	m_origin := rec.path if !rec.is_namespace else ""
	m_dir := rec.dir if rec.is_package else ""
	mk_init := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = mk_nm}), b = list_add([]u32{
		node_add(Node{kind = .Str_Lit, pos = pos, a = shown}),
		node_add(Node{kind = .Str_Lit, pos = pos, a = intern(m_origin)}),
		node_add(Node{kind = .Str_Lit, pos = pos, a = intern(m_dir)}),
		node_add(Node{kind = .Str_Lit, pos = pos, a = intern(rec.pkg)}),
	})})
	append(out, node_add(Node{kind = .Expr_Stmt, pos = pos, a = mk_init}))
	if !rec.self_replaced {
		return
	}
	sa_nm := intern("setattr")
	if rec.path != "" && !rec.is_namespace {
		mk := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = mk_nm}), b = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = pos, a = shown})})})
		sa := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = sa_nm}), b = list_add([]u32{mk, node_add(Node{kind = .Str_Lit, pos = pos, a = intern("__file__")}), node_add(Node{kind = .Str_Lit, pos = pos, a = intern(rec.path)})})})
		append(out, node_add(Node{kind = .Expr_Stmt, pos = pos, a = sa}))
	}
	if rec.is_package && rec.dir != "" {
		mk := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = mk_nm}), b = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = pos, a = shown})})})
		path_list := node_add(Node{kind = .List_Display, pos = pos, a = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = pos, a = intern(rec.dir)})})})
		sa := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = sa_nm}), b = list_add([]u32{mk, node_add(Node{kind = .Str_Lit, pos = pos, a = intern("__path__")}), path_list})})
		append(out, node_add(Node{kind = .Expr_Stmt, pos = pos, a = sa}))
	}
	mk := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = mk_nm}), b = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = pos, a = shown})})})
	sa_pkg := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = sa_nm}), b = list_add([]u32{mk, node_add(Node{kind = .Str_Lit, pos = pos, a = intern("__package__")}), node_add(Node{kind = .Str_Lit, pos = pos, a = intern(rec.pkg)})})})
	append(out, node_add(Node{kind = .Expr_Stmt, pos = pos, a = sa_pkg}))
}

// Expand the top-level statements of a module into `out`, once, at the first import that runs it.
ld_run_module :: proc(mi: int, out: ^[dynamic]u32, depth: int) {
	if ld_modules[mi].expanded {
		return
	}
	ld_modules[mi].expanded = true
	ld_modules[mi].expanding = true
	saved_mi := rw_mi
	saved_func := rw_in_func
	saved_shadow := rw_shadow
	saved_f := rw_f
	saved_bound_top := rw_bound_top
	saved_pending := ld_pending_dyn
	saved_defer := ld_defer_func_dyn
	saved_out_len := ld_cur_out_len
	ld_pending_dyn = make([dynamic]Ld_Pending_Dyn, 0, 4, context.temp_allocator)
	ld_defer_func_dyn = (depth == 0)
	rw_mi = mi
	rw_in_func = 0
	rw_shadow = make([dynamic]u32, 0, 16)
	rw_f = Rw_Fscope{}
	rw_bound_top = make(map[u32]bool, 32, context.temp_allocator)
	ld_emit_self_replaced_meta(mi, out)
	for stmt, i in list_get(nodes[ld_modules[mi].root].a) {
		ld_modules[mi].progress = i
		ld_cur_out_len = len(out^)
		sync_items := make([dynamic]Ld_Sync_Item, 0, 2, context.temp_allocator)
		ld_collect_sync_items(mi, stmt, &sync_items)
		sync_pos := nodes[stmt].pos
		sync_typing_nm: u32 = 0
		if ld_modules[mi].name_text == "typing" {
			sn := nodes[stmt]
			cand: u32 = 0
			if sn.kind == .Func_Def || sn.kind == .Class_Def {
				cand = sn.a
			} else if sn.kind == .Assign && nodes[sn.a].kind == .Name {
				cand = nodes[sn.a].a
			}
			if cand != 0 {
				ct := intern_get(cand)
				if ct == "_type_check" || ct == "_generic_class_getitem" || ct == "_generic_init_subclass" || ct == "Unpack" || ct == "ClassVar" || ct == "get_origin" || ct == "Any" {
					sync_typing_nm = cand
				}
			}
		}
		ld_rw_top(stmt, out, depth)
		if len(sync_items) > 0 {
			ld_emit_sync_items(mi, sync_pos, sync_items[:], out)
		}
		if sync_typing_nm != 0 {
			if ren, ok := ld_modules[mi].rename[sync_typing_nm]; ok {
				pos := nodes[stmt].pos
				mk := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("__canopy_mkmod")}), b = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = pos, a = intern("typing")})})})
				sa := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("setattr")}), b = list_add([]u32{mk, node_add(Node{kind = .Str_Lit, pos = pos, a = sync_typing_nm}), node_add(Node{kind = .Name, pos = pos, a = ren})})})
				append(out, node_add(Node{kind = .Expr_Stmt, pos = pos, a = sa}))
			}
		}
	}
	if mi > 0 && ld_modules[mi].sync_mod_obj {
		pos := nodes[ld_modules[mi].root].pos
		call := node_add(Node{kind = .Name, pos = pos, a = intern("__canopy_selfmod")})
		rw_module_value(call, mi)
		append(out, node_add(Node{kind = .Expr_Stmt, pos = pos, a = call}))
	}
	rw_mi = saved_mi
	rw_in_func = saved_func
	rw_shadow = saved_shadow
	rw_f = saved_f
	rw_bound_top = saved_bound_top
	ld_modules[mi].expanding = false
	pending := ld_pending_dyn
	ld_pending_dyn = saved_pending
	ld_defer_func_dyn = false
	ld_cur_out_len = saved_out_len
	shift := 0
	for entry in pending {
		if !ld_modules[entry.mi].dyn_pending {
			continue
		}
		mark := len(ld_pre)
		ld_expand_dynamic(entry.mi)
		added := len(ld_pre) - mark
		if added > 0 {
			inject_at_elems(out, entry.insert_pos + shift, ..ld_pre[mark:])
			shift += added
			resize(&ld_pre, mark)
		}
	}
	ld_defer_func_dyn = saved_defer
}

ld_finalize_sources :: proc() {
	clear(&all_source)
	clear(&source_units)
	base: u32 = 0
	for &rec, i in ld_modules {
		rec.base = base
		append(&all_source, ..rec.data)
		append(&source_units, Source_Unit {
			path = rec.path,
			base = base,
			length = u32(len(rec.data)),
			root = rec.root,
			is_main = rec.is_main,
		})
		if i > 0 && base > 0 {
			for n in rec.node_start ..< rec.node_end {
				nodes[n].pos += base
			}
		}
		base += u32(len(rec.data))
	}
	source = all_source[:]
	source_is_combined = len(ld_modules) > 1
	source_path = ld_modules[0].path
	module_root = ld_modules[0].root
}

// Called by fatal: when the error is inside a file that was imported, name the imports that led to it.
ld_fatal_trail :: proc(pos: u32) {
	if len(ld_modules) < 2 {
		return
	}
	mi := ld_cur
	if mi < 0 && source_is_combined && len(source_units) == len(ld_modules) {
		mi = unit_of_pos(pos)
	}
	for mi > 0 && mi < len(ld_modules) {
		rec := ld_modules[mi]
		fmt.eprintf("%s:%d:%d: error: import of '%s' is not supported: canopy cannot compile %s (the error above is the first one in it)\n", rec.from_path, rec.from_line, rec.from_col, rec.name_text, rec.path)
		mi = rec.from_mod
	}
}

load_user_modules_and_flatten :: proc(input_path: string, extra_paths: []string = nil) -> bool {
	ld_root_dir = ld_dir_of(input_path)
	ld_cli_paths = extra_paths
	clear(&ld_env_dirs)
	ld_env_probed = false
	clear(&ld_site_paths)
	ld_site_probed = false
	clear(&ld_ext_cache)
	clear(&ld_pkg_ext_cache)
	clear(&ld_dir_cache)
	ld_guarded_depth = 0
	ld_guarded_abort = false
	ld_guarded_allow_c = false
	ld_guarded_missing_ext = -1
	clear(&ld_guarded_failed)
	ld_func_depth = 0
	ld_shadows_globals = false
	clear(&ld_modules)
	clear(&ld_by_name)
	clear(&ld_stmt_info)
	clear(&ld_mod_obj_targets)
	clear(&ld_mod_obj_fn)
	clear(&ld_display_names)
	clear(&ld_sites)
	ld_sites_gen += 1
	ld_importers_gen = -1
	clear(&ld_importers_by_target)
	ld_reach_ready = false
	clear(&ld_funcs)
	clear(&ld_func_index)
	clear(&ld_refs)
	clear(&ld_attr_refs)
	clear(&ld_mod_refs)
	clear(&ld_name_attr_refs)
	clear(&ld_name_attr_vals)
	clear(&ld_val_names)
	clear(&ld_attr_chains)
	clear(&ld_escaped_mod_names)
	clear(&ld_direct_escaped_mods)
	clear(&ld_resolved_mod_attrs)
	clear(&ld_chain_escaped_mods)
	clear(&ld_mod_aliases_by_site)
	ld_chains_resolved = 0
	ld_esc_names_resolved = 0
	clear(&ld_pre)
	clear(&ld_guard_cache)
	clear(&ld_helper_cache)
	ld_partial_count = 0
	clear(&ld_dyn_annotation)
	clear(&ld_native_pre)
	clear(&ld_native_done)
	ld_all_reachable = false
	clear(&ld_globals_mods)
	clear(&ld_rt_meth_name)
	clear(&ld_rt_meth_cls)
	clear(&ld_cls_deferrable)
	clear(&ld_cls_def_pos)
	clear(&ld_cls_has_init_subclass)
	clear(&ld_mod_getattr_fn)
	clear(&ld_attr_prefixes)
	clear(&ld_deferred_globals)
	clear(&ld_deferred_global_set)
	clear(&ld_pure_dict_globals)
	clear(&ld_deferred_lazy)
	clear(&ld_dead_lazy_stmts)
	clear(&ld_const_str_loop)
	clear(&ld_var_str_prefixes)
	clear(&ld_fn_mod_vars)
	clear(&ld_mod_computed_refl)
	clear(&ld_pkg_computed_refl)
	clear(&ld_mod_all_attrs)
	clear(&ld_mod_refl_exprs)
	clear(&ld_mod_refl_chains)
	clear(&ld_mod_refl_names)
	ld_mod_refl_sync_gen = -1
	ld_mod_refl_sync_mods = -1
	ld_mod_refl_sync_n = -1
	ld_user_computed_refl = false
	ld_lib_computed_refl = false
	ld_user_eval_exec = false
	ld_has_subclasses_refl = false
	ld_has_unsafe_eval_exec = false
	ld_has_dyn_import = false
	ld_needs_rewrite = false
	ld_typing_loaded = false
	ld_redef_counter = 0
	ld_cur = -1
	main_rec := ld_new_module(u32(Name_Id.Dunder_Main), Ld_Found{kind = .File, path = source_path, dir = ld_root_dir}, -1)
	main_rec.name_text = "__main__"
	main_rec.pkg = ""
	main_rec.data = source
	main_rec.root = module_root
	main_rec.node_start = 0
	main_rec.node_end = u32(len(nodes))
	main_rec.is_main = true
	append(&ld_modules, main_rec)
	ld_by_name[u32(Name_Id.Dunder_Main)] = 0
	ld_static_names(0, nodes[module_root].a)
	ld_prefetch_waves(module_root, source_path)
	ld_scan_module(0)
	ld_fixpoint()
	clear(&ld_preparsed)
	par_reset_stage()
	for &ls in ld_deferred_lazy {
		if !ls.scanned {
			ld_needs_rewrite = true
		}
	}
	if len(ld_modules) == 1 && !ld_needs_rewrite {
		return false
	}
	if len(ld_modules) > 1 {
		ld_finalize_sources()
	}
	ld_build_reach_cache()
	for mi in 1 ..< len(ld_modules) {
		if ld_allows_c_fallback(mi) && !ld_in_lib(ld_modules[mi].path) && ld_modules[mi].used_hasattr_fold {
			ld_declare_lib_dead_names(mi)
		}
	}
	for mi in 0 ..< len(ld_modules) {
		ld_collect_defs_module(mi)
	}
	for &ls in ld_deferred_lazy {
		if ls.scanned {
			continue
		}
		mi := ls.ctx.mi
		needed := make([dynamic]u32, 0, len(ls.names))
		for nm in ls.names {
			if _, exists := ld_modules[mi].exports[nm]; !exists {
				append(&needed, nm)
				if mi > 0 {
					mangled := ld_mangle(mi, nm)
					ld_modules[mi].rename[nm] = mangled
					ld_add_export(mi, nm, .Global, mangled, false, ls.ctx.top)
				}
			}
		}
		ld_dead_lazy_stmts[ls.stmt] = needed[:]
	}
	ld_detect_dyn_attr_mods()
	for mi in 0 ..< len(ld_modules) {
		ld_compute(mi)
	}
	ld_decide_hoists()
	ld_mark_eval_mod_objs()
	inert_out := make([dynamic]u32, 0, 64)
	hoist_visiting := make(map[int]bool, len(ld_modules), context.temp_allocator)
	run_hoisted :: proc(mi: int, out: ^[dynamic]u32, visiting: ^map[int]bool) {
		if ld_modules[mi].expanded || visiting[mi] {
			return
		}
		visiting[mi] = true
		for stmt in ld_modules[mi].sites {
			for t in ld_sites[stmt].chain {
				if t != mi && ld_modules[t].hoist {
					run_hoisted(t, out, visiting)
				}
			}
		}
		ld_run_module(mi, out, 0)
	}
	for mi in 1 ..< len(ld_modules) {
		if ld_modules[mi].hoist {
			run_hoisted(mi, &inert_out, &hoist_visiting)
		}
	}
	main_out := make([dynamic]u32, 0, 64)
	ld_run_module(0, &main_out, 0)
	mod_obj_out := make([dynamic]u32, 0, 16)
	ld_emit_mod_objs(&mod_obj_out)
	final := make([dynamic]u32, 0, len(main_out) + len(inert_out) + len(ld_native_pre))
	keep_doc := len(main_out) > 0 && nodes[main_out[0]].kind == .Expr_Stmt && nodes[nodes[main_out[0]].a].kind == .Str_Lit
	first := 0
	if keep_doc {
		append(&final, main_out[0])
		first = 1
	}
	append(&final, ..ld_native_pre[:])
	append(&final, ..mod_obj_out[:])
	append(&final, ..inert_out[:])
	append(&final, ..main_out[first:])
	nodes[ld_modules[0].root].a = list_add(final[:])
	module_root = ld_modules[0].root
	return true
}




ld_mark_eval_mod_objs :: proc() {
	has_dyn_imp := ld_has_dyn_import
	if !ld_has_unsafe_eval_exec && !has_dyn_imp {
		return
	}
	wanted: map[string]bool
	if !has_dyn_imp {
		wanted = make(map[string]bool, 16, context.temp_allocator)
		seen := make([]bool, len(intern_names), context.temp_allocator)
		for nd in nodes {
			if nd.kind != .Str_Lit {
				continue
			}
			if int(nd.a) < len(seen) {
				if seen[nd.a] {
					continue
				}
				seen[nd.a] = true
			}
			s := intern_get(nd.a)
			if len(s) < 6 || !strings.contains(s, "import") {
				continue
			}
			// Scan for `from <dotted> import` or `import <dotted>` tokens inside dynamic code strings.
			rest := s
			for len(rest) > 0 {
				idx := strings.index(rest, "from ")
				if idx < 0 {
					break
				}
				rest = rest[idx + 5:]
				end := 0
				for end < len(rest) {
					c := rest[end]
					if (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' {
						end += 1
					} else {
						break
					}
				}
				if end > 0 {
					wanted[rest[:end]] = true
				}
			}
		}
	}
	for mi in 1 ..< len(ld_modules) {
		if ld_modules[mi].self_replaced {
			continue
		}
		if has_dyn_imp || ld_modules[mi].parent == -1 || wanted[ld_modules[mi].name_text] {
			ld_modules[mi].sync_mod_obj = true
		}
	}
}

// Resolve a module-reference expression inside module `mi` to a loaded module index, or -1 if unknown.
ld_dyn_expr_mod_idx :: proc(mi: int, n: u32, mod_vars: map[u32]int, aliases: map[u32]int) -> int {
	if n == 0 {
		return -1
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Name:
		if t, ok := mod_vars[nd.a]; ok {
			return t
		}
		if t, ok := aliases[nd.a]; ok {
			return t
		}
	case .Call:
		args := list_get(nd.b)
		cn := ""
		if nodes[nd.a].kind == .Name {
			cn = intern_get(nodes[nd.a].a)
		} else if nodes[nd.a].kind == .Attribute {
			cn = intern_get(nodes[nd.a].b)
		}
		if (cn == "__import__" || cn == "import_module") && len(args) >= 1 {
			a0 := nodes[args[0]]
			if a0.kind == .Name && a0.a == u32(Name_Id.Dunder_Name) {
				return mi
			}
			if a0.kind == .Str_Lit {
				target_name := intern_get(a0.a)
				if target_name == ld_shown_name(mi) {
					return mi
				}
				if idx, ok := ld_by_name[a0.a]; ok && idx > 0 {
					return idx
				}
			}
		}
	case .Subscript:
		// sys.modules[__name__] or sys.modules["mod"]
		obj := nodes[nd.a]
		if obj.kind == .Attribute && intern_get(obj.b) == "modules" {
			key := nodes[nd.b]
			if key.kind == .Name && key.a == u32(Name_Id.Dunder_Name) {
				return mi
			}
			if key.kind == .Str_Lit {
				target_name := intern_get(key.a)
				if target_name == ld_shown_name(mi) {
					return mi
				}
				if idx, ok := ld_by_name[key.a]; ok && idx > 0 {
					return idx
				}
			}
		}
	}
	return -1
}

// Detect modules that dynamically mutate their own (or another module's) attributes via
// setattr/delattr/globals()/vars()/__dict__ or `from <dyn> import *`.
ld_detect_dyn_attr_mods :: proc() {
	mark_dyn :: proc(target: int) {
		if target <= 0 || target >= len(ld_modules) {
			return
		}
		if ld_in_lib(ld_modules[target].path) {
			return
		}
		ld_modules[target].has_dyn_attrs = true
		ld_modules[target].sync_mod_obj = true
		ld_has_dyn_attr_mods = true
		if ld_globals_mods == nil {
			ld_globals_mods = make(map[int]bool)
		}
		ld_globals_mods[target] = true
	}
	getframe_mods := make(map[int]bool, 8, context.temp_allocator)
	for mi in 0 ..< len(ld_modules) {
		rec := ld_modules[mi]
		aliases := make(map[u32]int, 16, context.temp_allocator)
		for st in rec.sites {
			if site, known := ld_sites[st]; known {
				for b in site.binds {
					if b.kind == .Alias && b.target > 0 {
						aliases[b.name] = b.target
					}
				}
			}
		}
		mod_vars := make(map[u32]int, 8, context.temp_allocator)
		for idx := rec.node_start; idx < rec.node_end; idx += 1 {
			nd := nodes[idx]
			if nd.kind == .Assign && nodes[nd.a].kind == .Name {
				if t := ld_dyn_expr_mod_idx(mi, nd.b, mod_vars, aliases); t > 0 {
					mod_vars[nodes[nd.a].a] = t
				}
			}
		}
		has_getframe := false
		has_f_globals := false
		has_dict_mut := false
		for idx := rec.node_start; idx < rec.node_end; idx += 1 {
			nd := nodes[idx]
			#partial switch nd.kind {
			case .Attribute:
				an := intern_get(nd.b)
				if an == "_getframe" {
					has_getframe = true
				} else if an == "f_globals" {
					has_f_globals = true
				}
			case .Del:
				for t in list_get(nd.a) {
					if nodes[t].kind == .Subscript {
						has_dict_mut = true
					}
				}
			case .Call:
				args := list_get(nd.b)
				if nodes[nd.a].kind == .Name {
					cn := intern_get(nodes[nd.a].a)
					if (cn == "setattr" || cn == "delattr") && len(args) >= 2 {
						if t := ld_dyn_expr_mod_idx(mi, args[0], mod_vars, aliases); t > 0 {
							mark_dyn(t)
						}
					}
				} else if nodes[nd.a].kind == .Attribute {
					mname := intern_get(nodes[nd.a].b)
					if mname == "update" || mname == "setdefault" || mname == "pop" || mname == "clear" {
						has_dict_mut = true
						recv := nodes[nodes[nd.a].a]
						if recv.kind == .Call && nodes[recv.a].kind == .Name && len(list_get(recv.b)) == 0 {
							fn := intern_get(nodes[recv.a].a)
							if fn == "globals" || fn == "vars" {
								mark_dyn(mi)
							}
						} else if recv.kind == .Call && nodes[recv.a].kind == .Name && intern_get(nodes[recv.a].a) == "vars" && len(list_get(recv.b)) == 1 {
							if t := ld_dyn_expr_mod_idx(mi, list_get(recv.b)[0], mod_vars, aliases); t > 0 {
								mark_dyn(t)
							}
						} else if recv.kind == .Attribute && intern_get(recv.b) == "__dict__" {
							if t := ld_dyn_expr_mod_idx(mi, recv.a, mod_vars, aliases); t > 0 {
								mark_dyn(t)
							}
						}
					}
				}
			case .Assign:
				if nodes[nd.a].kind == .Subscript {
					has_dict_mut = true
					sub_obj := nodes[nodes[nd.a].a]
					if sub_obj.kind == .Call && nodes[sub_obj.a].kind == .Name && len(list_get(sub_obj.b)) == 0 {
						fn := intern_get(nodes[sub_obj.a].a)
						if fn == "globals" || fn == "vars" {
							mark_dyn(mi)
						}
					} else if sub_obj.kind == .Call && nodes[sub_obj.a].kind == .Name && intern_get(nodes[sub_obj.a].a) == "vars" && len(list_get(sub_obj.b)) == 1 {
						if t := ld_dyn_expr_mod_idx(mi, list_get(sub_obj.b)[0], mod_vars, aliases); t > 0 {
							mark_dyn(t)
						}
					} else if sub_obj.kind == .Attribute && intern_get(sub_obj.b) == "__dict__" {
						if t := ld_dyn_expr_mod_idx(mi, sub_obj.a, mod_vars, aliases); t > 0 {
							mark_dyn(t)
						}
					}
				}
			}
		}
		if has_getframe && has_f_globals && has_dict_mut && !ld_in_lib(rec.path) {
			getframe_mods[mi] = true
		}
	}
	// Any module importing from a helper module that inspects caller frames via sys._getframe (e.g. anyio._lazyimport)
	// needs its own sys.modules[__name__].__dict__ live-synced during init.
	if len(getframe_mods) > 0 {
		for mi in 1 ..< len(ld_modules) {
			for st in ld_modules[mi].sites {
				if site, known := ld_sites[st]; known {
					for t in site.chain {
						if getframe_mods[t] {
							mark_dyn(mi)
						}
					}
				}
			}
		}
	}
	// Transitive propagation across `from <dyn> import *`.
	changed := true
	for changed {
		changed = false
		for mi in 0 ..< len(ld_modules) {
			for t in ld_modules[mi].star_from {
				if t > 0 && t < len(ld_modules) && ld_modules[t].has_dyn_attrs {
					found := false
					for ex in ld_modules[mi].dyn_star_from {
						if ex == t {
							found = true
							break
						}
					}
					if !found {
						append(&ld_modules[mi].dyn_star_from, t)
						changed = true
					}
					if mi > 0 && !ld_modules[mi].has_dyn_attrs {
						mark_dyn(mi)
						changed = true
					}
				}
			}
		}
	}
}

ld_display_names: map[u32]u32 // mangled name id -> original (unmangled) interned name





















// ---------------------------------------------------------------------------
// AST rewriting (mangled module names, module attributes, __name__)
// ---------------------------------------------------------------------------











// ---------------------------------------------------------------------------
// Expansion (inlining module top-level statements at first import)
// ---------------------------------------------------------------------------


