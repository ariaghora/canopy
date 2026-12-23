package main

import "core:crypto/sha2"
import "core:fmt"
import "core:os"
import "core:slice"
import "core:strings"
import "core:time"

// Per-subsystem object cache for the split C11 runtime and split Python module translation units.
//
// Each runtime translation unit (RT_UNITS) and each Python module C file is cached separately as
// `<kind>-<key>-<sha256 of the object>.o` in the cache directory:
//   * <kind> is "rt" for a runtime subsystem object and "tu" for a Python module object;
//   * <key> is the first 128 bits of a SHA-256 over the cache format, kind, compiler fingerprint (resolved path,
//     size, mtime, `--version`, `-dumpmachine`, RT_CC_ENV), compile flags (RT_CC_FLAGS), and the exact input
//     source bytes (for a runtime TU: rt.h, rt_internal.h, and that TU's own .c/.inc/.h dependencies; for a
//     Python module TU: rt.h and the generated C text of that module);
//   * the second hash is the SHA-256 of the object itself, so a lookup proves the file is intact: a truncated,
//     edited or corrupt entry fails the check, is deleted, and is compiled again.
// A store writes a temporary file in the same directory and renames it, so concurrent canopy runs never see a
// partial entry. Pruning keeps the newest RT_CACHE_KEEP runtime entries and TU_CACHE_KEEP module entries.

RT_CACHE_FORMAT :: "canopy-object-5" // bump whenever object layout or key semantics change
RT_CACHE_KEEP :: 256 // pruning keeps the newest 256 runtime subsystem entries (`rt-...`)
TU_CACHE_KEEP :: 2048 // and the newest 2048 module entries (`tu-...`); a hit makes an entry the newest
EXT_PROBE_CACHE_KEEP :: 256 // and the newest 256 external C-library probe entries (`ext-*.probe`)
PCH_CACHE_KEEP :: 32 // and the newest 32 precompiled header pairs (`pch-*.pch` + `pch-*.h`)
CCFP_CACHE_KEEP :: 64 // and the newest 64 compiler fingerprint entries (`ccfp-*.fp`)
CACHE_PRUNE_GRACE :: 15 * time.Minute // never prune entries touched recently (guards concurrent in-place linkers/PCH readers)

// Probed compiler/linker capabilities cached alongside `cc_fingerprint`.
Cc_Caps :: struct {
	is_clang:     bool,
	has_oz:       bool, // compiler accepts -Oz (and defines __OPTIMIZE_SIZE__ on clang)
	has_os:       bool, // compiler accepts -Os (and defines __OPTIMIZE_SIZE__ on clang)
	has_hidden:   bool, // compiler accepts -fvisibility=hidden
	has_icf_safe: bool, // ELF linker accepts -Wl,--icf=safe
}

// Best size-optimization flag supported by `cc` (-Oz -> -Os -> -O2 fallback for compilers like GCC < 12 or TinyCC).
cc_size_opt_flag :: proc(caps: Cc_Caps) -> string {
	if caps.has_oz {
		return "-Oz"
	}
	if caps.has_os {
		return "-Os"
	}
	return "-O2"
}

// Build the exact compile flag list for one TU. Both the compiler invocation and the cache key use this list, so
// tiered, --size, --O2, hidden-visibility, and main-TU objects can never collide in the cache.
cc_compile_flags :: proc(caps: Cc_Caps, for_size: bool, hidden: bool) -> []string {
	flags := make([dynamic]string, 0, 7)
	append(&flags, "-std=c11")
	append(&flags, cc_size_opt_flag(caps) if for_size else "-O2")
	if hidden && caps.has_hidden {
		append(&flags, "-fvisibility=hidden")
	}
	when ODIN_OS != .Darwin && ODIN_OS != .Windows {
		append(&flags, "-ffunction-sections", "-fdata-sections")
	}
	append(&flags, "-c")
	return flags[:]
}

// Cold runtime units (stdlib/auxiliary C modules) compiled for size (-Oz/-Os) in tiered mode;
// all core VM/GC/container/object/dispatch/numeric/string/event-loop units stay at -O2.
rt_unit_is_cold :: proc(name: string) -> bool {
	switch name {
	case "rt_unicode", "rt_codecs",
		"rt_core_abc", "rt_core_genalias", "rt_core_atexit", "rt_core_types",
		"rt_core_codecs", "rt_core_eval", "rt_core_contextvars", "rt_core_string",
		"rt_core_imp", "rt_core_signal", "rt_core_opcode", "rt_core__typing",
		"rt_core_tokenize", "rt_core_unicodedata", "rt_core_warnings", "rt_core_ast",
		"rt_core_marshal", "rt_core_ctypes", "rt_core_posixsubprocess",
		"rt_core_termios", "rt_core_fcntl", "rt_core_socket", "rt_core_binascii",
		"rt_core_scproxy":
		return true
	}
	return false
}

rt_unit_for_size :: proc(mode: Opt_Mode, cold: bool) -> bool {
	switch mode {
	case .Size:
		return true
	case .Speed:
		return false
	case .Tiered:
		return cold
	}
	return false
}

split_unit_for_size :: proc(mode: Opt_Mode, u: Split_Unit) -> bool {
	switch mode {
	case .Size:
		return true
	case .Speed:
		return false
	case .Tiered:
		if u.owner == 0 {
			return false // main user module: always -O2
		}
		if u.owner < 0 || u.init_only {
			return true // canopy_sbox (-2) or init-only split unit: -Oz/-Os
		}
		if u.owner < len(ld_modules) {
			m := ld_modules[u.owner]
			if ld_in_lib(m.path) || m.is_third_party {
				return true // CPython Lib/ or third-party (site-packages / PYTHONPATH / --path): -Oz/-Os
			}
		}
		return false // user helper module alongside the script: -O2
	}
	return false
}

// Environment variables that change what the C compiler produces from the same source and flags.
RT_CC_ENV := [?]string {
	"SDKROOT",
	"DEVELOPER_DIR",
	"CPATH",
	"C_INCLUDE_PATH",
	"MACOSX_DEPLOYMENT_TARGET",
	"GCC_EXEC_PREFIX",
	"COMPILER_PATH",
	"SOURCE_DATE_EPOCH",
}

// One standalone plain-C11 translation unit of runtime/. Every unit also depends on rt.h and rt_internal.h, which
// rt_unit_cache_key always hashes in addition to `deps`.
// Units with empty `native_mods` are always-linked core VM units; units with non-empty `native_mods` are compiled,
// cached, archived, and linked ONLY when referenced by post-prune live code (or transitively via `unit_deps`).
Rt_Unit :: struct {
	name:        string,
	src:         string,
	deps:        []string,
	native_mods: []string,
	unit_deps:   []string,
}

RT_UNITS := [?]Rt_Unit {
	{name = "rt_base", src = "rt_base.c", deps = {"rt_base.c"}},
	{name = "rt_gc", src = "rt_gc.c", deps = {"rt_gc.c", "rt_gc_alloc.inc", "rt_gc_mark.inc", "rt_gc_sweep.inc"}},
	{name = "rt_unicode", src = "rt_unicode.c", deps = {"rt_unicode.c", "unicode_tables.h"}},
	{name = "rt_codecs", src = "rt_codecs.c", deps = {"rt_codecs.c", "codec_tables.h"}},
	{name = "rt_str", src = "rt_str.c", deps = {"rt_str.c", "rt_str.inc"}},
	{name = "rt_big", src = "rt_big.c", deps = {"rt_big.c", "rt_big.inc"}},
	{name = "rt_cont", src = "rt_cont.c", deps = {"rt_cont.c", "rt_cont.inc"}},
	{name = "rt_val", src = "rt_val.c", deps = {"rt_val.c", "rt_val.inc"}},
	{name = "rt_set", src = "rt_set.c", deps = {"rt_set.c", "rt_set.inc"}},
	{name = "rt_bytes", src = "rt_bytes.c", deps = {"rt_bytes.c", "rt_bytes.inc"}},
	{name = "rt_complex", src = "rt_complex.c", deps = {"rt_complex.c", "rt_complex.inc"}},
	{name = "rt_meth", src = "rt_meth.c", deps = {"rt_meth.c", "rt_dunder.inc", "rt_meth.inc"}},
	{name = "rt_obj", src = "rt_obj.c", deps = {"rt_obj.c", "rt_attrnames.inc", "rt_name_cls.inc", "rt_shape.inc", "rt_inst.inc", "rt_call.inc", "rt_ic.inc", "rt_sig.inc", "rt_descr.inc", "rt_suggest.inc", "rt_dirnames.inc"}},
	{name = "rt_cls", src = "rt_cls.c", deps = {"rt_cls.c", "rt_payload.inc", "rt_cls.inc"}},
	{name = "rt_exc", src = "rt_exc.c", deps = {"rt_exc.c", "rt_exc.inc"}},
	{name = "rt_fmt", src = "rt_fmt.c", deps = {"rt_fmt.c", "rt_fmt.inc", "rt_format.inc"}},
	{name = "rt_iterfn", src = "rt_iterfn.c", deps = {"rt_iterfn.c", "rt_iterfn.inc", "rt_unpack.inc", "rt_f3.inc"}},
	{name = "rt_gen", src = "rt_gen.c", deps = {"rt_gen.c", "rt_gen.inc"}},
	{name = "rt_math", src = "rt_math.c", deps = {"rt_math.c", "rt_math.inc"}},
	{name = "rt_tstr", src = "rt_tstr.c", deps = {"rt_tstr.c", "rt_tstr.inc"}},
	{name = "rt_core", src = "rt_core.c", deps = {"rt_core.c", "rt_core.inc"}},
	{name = "rt_core_genalias", src = "rt_core_genalias.c", deps = {"rt_core_genalias.c", "rt_core_genalias.inc"}},
	{name = "rt_core_random", src = "rt_core_random.c", deps = {"rt_core_random.c", "rt_core_random.inc"}, native_mods = {"_random"}},
	{name = "rt_core_itertools", src = "rt_core_itertools.c", deps = {"rt_core_itertools.c", "rt_core_itertools.inc"}, native_mods = {"itertools"}},
	{name = "rt_core_sys", src = "rt_core_sys.c", deps = {"rt_core_sys.c", "rt_core_sys.inc"}, native_mods = {"sys"}},
	{name = "rt_core_posix", src = "rt_core_posix.c", deps = {"rt_core_posix.c", "rt_core_posix_fs.inc", "rt_core_posix.inc"}, native_mods = {"posix", "errno"}},
	{name = "rt_core_io", src = "rt_core_io.c", deps = {"rt_core_io.c", "rt_core_io.inc"}, native_mods = {"_io"}, unit_deps = {"rt_core_posix"}},
	{name = "rt_core_time", src = "rt_core_time.c", deps = {"rt_core_time.c", "rt_core_time.inc"}, native_mods = {"time"}},
	{name = "rt_core_thread", src = "rt_core_thread.c", deps = {"rt_core_thread.c", "rt_core_thread.inc"}, native_mods = {"_thread"}, unit_deps = {"rt_core_time"}},
	{name = "rt_core_builtins", src = "rt_core_builtins.c", deps = {"rt_core_builtins.c", "rt_core_builtins.inc"}, native_mods = {"builtins", "_weakref"}},
	{name = "rt_core_bisect", src = "rt_core_bisect.c", deps = {"rt_core_bisect.c", "rt_core_bisect.inc"}, native_mods = {"_bisect"}},
	{name = "rt_core_sha2", src = "rt_core_sha2.c", deps = {"rt_core_sha2.c", "rt_core_sha2.inc"}, native_mods = {"_sha2"}},
	{name = "rt_core_operator", src = "rt_core_operator.c", deps = {"rt_core_operator.c", "rt_core_operator.inc"}, native_mods = {"_operator"}},
	{name = "rt_core_abc", src = "rt_core_abc.c", deps = {"rt_core_abc.c", "rt_core_abc.inc"}, native_mods = {"_abc"}},
	{name = "rt_core_atexit", src = "rt_core_atexit.c", deps = {"rt_core_atexit.c", "rt_core_atexit.inc"}, native_mods = {"atexit"}},
	{name = "rt_core_gc", src = "rt_core_gc.c", deps = {"rt_core_gc.c", "rt_core_gc.inc"}, native_mods = {"gc"}},
	{name = "rt_core_collections", src = "rt_core_collections.c", deps = {"rt_core_collections.c", "rt_core_collections.inc"}, native_mods = {"_collections"}},
	{name = "rt_core_sre", src = "rt_core_sre.c", deps = {"rt_core_sre.c", "rt_core_sre.inc"}, native_mods = {"_sre"}},
	{name = "rt_core_types", src = "rt_core_types.c", deps = {"rt_core_types.c", "rt_core_types.inc"}, native_mods = {"_types"}},
	{name = "rt_core_codecs", src = "rt_core_codecs.c", deps = {"rt_core_codecs.c", "rt_core_codecs.inc"}, native_mods = {"_codecs"}},
	{name = "rt_core_eval", src = "rt_core_eval.c", deps = {"rt_core_eval.c", "rt_core_eval.inc", "rt_core_eval_ast.inc"}, native_mods = {"_eval"}, unit_deps = {"rt_core_ast", "rt_core_builtins"}},
	{name = "rt_core_cmath", src = "rt_core_cmath.c", deps = {"rt_core_cmath.c", "rt_core_cmath.inc"}, native_mods = {"cmath"}},
	{name = "rt_core_contextvars", src = "rt_core_contextvars.c", deps = {"rt_core_contextvars.c", "rt_core_contextvars.inc"}, native_mods = {"_contextvars"}},
	{name = "rt_core_string", src = "rt_core_string.c", deps = {"rt_core_string.c", "rt_core_string.inc"}, native_mods = {"_string"}},
	{name = "rt_core_imp", src = "rt_core_imp.c", deps = {"rt_core_imp.c", "rt_core_imp.inc"}, native_mods = {"_imp"}},
	{name = "rt_core_signal", src = "rt_core_signal.c", deps = {"rt_core_signal.c", "rt_core_signal.inc"}, native_mods = {"_signal"}},
	{name = "rt_core_opcode", src = "rt_core_opcode.c", deps = {"rt_core_opcode.c", "rt_core_opcode.inc", "opcode_tables.h"}, native_mods = {"_opcode"}},
	{name = "rt_core_struct", src = "rt_core_struct.c", deps = {"rt_core_struct.c", "rt_core_struct.inc"}, native_mods = {"_struct"}},
	{name = "rt_core__typing", src = "rt_core__typing.c", deps = {"rt_core__typing.c", "rt_core__typing.inc"}, native_mods = {"_typing"}},
	{name = "rt_core_tokenize", src = "rt_core_tokenize.c", deps = {"rt_core_tokenize.c", "rt_core_tokenize.inc"}, native_mods = {"_tokenize"}},
	{name = "rt_core_unicodedata", src = "rt_core_unicodedata.c", deps = {"rt_core_unicodedata.c", "rt_core_unicodedata.inc", "unicodedata_tables.h"}, native_mods = {"unicodedata"}},
	{name = "rt_core_array", src = "rt_core_array.c", deps = {"rt_core_array.c", "rt_core_array.inc"}, native_mods = {"array"}},
	{name = "rt_core_warnings", src = "rt_core_warnings.c", deps = {"rt_core_warnings.c", "rt_core_warnings.inc"}, native_mods = {"_warnings"}},
	{name = "rt_core_ast", src = "rt_core_ast.c", deps = {"rt_core_ast.c", "rt_core_ast.inc"}, native_mods = {"_ast"}},
	{name = "rt_core_marshal", src = "rt_core_marshal.c", deps = {"rt_core_marshal.c", "rt_core_marshal.inc"}, native_mods = {"marshal"}},
	{name = "rt_core_select", src = "rt_core_select.c", deps = {"rt_core_select.c", "rt_core_select.inc"}, native_mods = {"select"}},
	{name = "rt_core_posixsubprocess", src = "rt_core_posixsubprocess.c", deps = {"rt_core_posixsubprocess.c", "rt_core_posixsubprocess.inc"}, native_mods = {"_posixsubprocess"}},
	{name = "rt_core_termios", src = "rt_core_termios.c", deps = {"rt_core_termios.c", "rt_core_termios.inc"}, native_mods = {"termios"}},
	{name = "rt_core_fcntl", src = "rt_core_fcntl.c", deps = {"rt_core_fcntl.c", "rt_core_fcntl.inc"}, native_mods = {"fcntl"}},
	{name = "rt_core_socket", src = "rt_core_socket.c", deps = {"rt_core_socket.c", "rt_core_socket.inc"}, native_mods = {"_socket"}},
	{name = "rt_core_binascii", src = "rt_core_binascii.c", deps = {"rt_core_binascii.c", "rt_core_binascii.inc"}, native_mods = {"binascii"}},
	{name = "rt_core_scproxy", src = "rt_core_scproxy.c", deps = {"rt_core_scproxy.c", "rt_core_scproxy.inc"}, native_mods = {"_scproxy"}},
	{name = "rt_core_functools", src = "rt_core_functools.c", deps = {"rt_core_functools.c", "rt_core_functools.inc"}, native_mods = {"_functools"}},
	{name = "rt_core_math", src = "rt_core_math.c", deps = {"rt_core_math.c", "rt_core_math.inc"}, native_mods = {"math"}},
}

// One optional runtime translation unit backed by an external system/Homebrew library.
// Compiled and linked ONLY when `native_mod` is referenced in `em_native_mods`.
Ext_Rt_Unit :: struct {
	unit:          Rt_Unit,
	native_mod:    string,
	define:        string,
	pkg_name:      string,
	fallback_libs: []string,
	homebrew_pkg:  string,
	header:        string,
	probe_c:       string,
	extra_unit:    Rt_Unit, // optional second TU, compiled WITHOUT -fvisibility=hidden (exports symbols to dlopen'ed extension modules)
	unit_deps:     []string, // RT_UNITS names required at link time when this external unit is active
}

EXT_RT_UNITS := [?]Ext_Rt_Unit {
	{
		unit          = {name = "rt_core_sqlite3", src = "rt_core_sqlite3.c", deps = {"rt_core_sqlite3.c", "rt_core_sqlite3.inc"}},
		native_mod    = "_sqlite3",
		define        = "CANOPY_WITH_SQLITE3",
		pkg_name      = "sqlite3",
		fallback_libs = {"-lsqlite3"},
		header        = "sqlite3.h",
		probe_c       = "#include <sqlite3.h>\nint main(void) { return sqlite3_libversion() == 0; }\n",
	},
	{
		unit          = {name = "rt_core_pyexpat", src = "rt_core_pyexpat.c", deps = {"rt_core_pyexpat.c", "rt_core_pyexpat.inc"}},
		native_mod    = "pyexpat",
		define        = "CANOPY_WITH_PYEXPAT",
		pkg_name      = "expat",
		fallback_libs = {"-lexpat"},
		header        = "expat.h",
		probe_c       = "#include <expat.h>\nint main(void) { return XML_ExpatVersion() == 0; }\n",
	},
	{
		unit          = {name = "rt_core_zlib", src = "rt_core_zlib.c", deps = {"rt_core_zlib.c", "rt_core_zlib.inc"}},
		native_mod    = "zlib",
		define        = "CANOPY_WITH_ZLIB",
		pkg_name      = "zlib",
		fallback_libs = {"-lz"},
		header        = "zlib.h",
		probe_c       = "#include <zlib.h>\nint main(void) { return zlibVersion() == 0; }\n",
	},
	{
		unit          = {name = "rt_core_bz2", src = "rt_core_bz2.c", deps = {"rt_core_bz2.c", "rt_core_bz2.inc"}},
		native_mod    = "_bz2",
		define        = "CANOPY_WITH_BZ2",
		pkg_name      = "bzip2",
		fallback_libs = {"-lbz2"},
		header        = "bzlib.h",
		probe_c       = "#include <bzlib.h>\nint main(void) { return BZ2_bzlibVersion() == 0; }\n",
	},
	{
		unit          = {name = "rt_core_lzma", src = "rt_core_lzma.c", deps = {"rt_core_lzma.c", "rt_core_lzma.inc"}},
		native_mod    = "_lzma",
		define        = "CANOPY_WITH_LZMA",
		pkg_name      = "liblzma",
		fallback_libs = {"-llzma"},
		homebrew_pkg  = "xz",
		header        = "lzma.h",
		probe_c       = "#include <lzma.h>\nint main(void) { return lzma_version_number() == 0; }\n",
	},
	{
		unit          = {name = "rt_core_ssl", src = "rt_core_ssl.c", deps = {"rt_core_ssl.c", "rt_core_ssl.inc"}},
		native_mod    = "_ssl",
		define        = "CANOPY_WITH_SSL",
		pkg_name      = "openssl",
		fallback_libs = {"-lssl", "-lcrypto"},
		homebrew_pkg  = "openssl@3",
		header        = "openssl/ssl.h",
		probe_c       = "#include <openssl/ssl.h>\n#include <openssl/evp.h>\nint main(void) { return TLS_method() == 0 || EVP_sha256() == 0; }\n",
		unit_deps     = {"rt_core_socket"},
	},
	{
		unit          = {name = "rt_core_hashlib", src = "rt_core_hashlib.c", deps = {"rt_core_hashlib.c", "rt_core_hashlib.inc"}},
		native_mod    = "_hashlib",
		define        = "CANOPY_WITH_HASHLIB",
		pkg_name      = "libcrypto",
		fallback_libs = {"-lcrypto"},
		homebrew_pkg  = "openssl@3",
		header        = "openssl/evp.h",
		probe_c       = "#include <openssl/core_names.h>\n#include <openssl/evp.h>\n#include <openssl/params.h>\nint main(void) { return EVP_sha256() == 0; }\n",
	},
	{
		unit          = {name = "rt_core_ctypes", src = "rt_core_ctypes.c", deps = {"rt_core_ctypes.c", "rt_core_ctypes.inc"}},
		native_mod    = "_ctypes",
		define        = "CANOPY_WITH_CTYPES",
		pkg_name      = "libffi",
		fallback_libs = {"-lffi"},
		homebrew_pkg  = "libffi",
		header        = "ffi.h",
		probe_c       = "#include <ffi.h>\nint main(void) { ffi_cif cif; return ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 0, &ffi_type_void, 0) != FFI_OK; }\n",
	},
	{
		unit          = {name = "rt_core_cffi_backend", src = "rt_core_cffi_backend.c", deps = {"rt_core_cffi_backend.c", "rt_core_cffi_backend.inc"}},
		extra_unit    = {name = "rt_core_cffi_shim", src = "rt_core_cffi_shim.c", deps = {"rt_core_cffi_shim.c"}},
		native_mod    = "_cffi_backend",
		define        = "CANOPY_WITH_CFFI_BACKEND",
		pkg_name      = "libffi",
		fallback_libs = {"-lffi"},
		homebrew_pkg  = "libffi",
		header        = "ffi.h",
		probe_c       = "#include <ffi.h>\nint main(void) { ffi_cif cif; return ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 0, &ffi_type_void, 0) != FFI_OK; }\n",
	},
}

// The Py* symbols of runtime/rt_core_cffi_shim.c that a CFFI 1.0 API-mode extension module binds against the executable.
// Only a binary that links the shim (native _cffi_backend, no --pybridge) exports them.
CFFI_SHIM_EXPORTS :: [?]string {
	"PyArg_UnpackTuple", "PyBool_FromLong", "PyErr_Clear", "PyErr_Format", "PyErr_Occurred", "PyErr_SetString",
	"PyEval_RestoreThread", "PyEval_SaveThread", "PyFloat_AsDouble", "PyFloat_FromDouble", "PyImport_ImportModule",
	"PyLong_AsLong", "PyLong_AsLongLong", "PyLong_AsUnsignedLong", "PyLong_AsUnsignedLongLong", "PyLong_AsVoidPtr",
	"PyLong_FromLong", "PyLong_FromLongLong", "PyLong_FromSize_t", "PyLong_FromSsize_t", "PyLong_FromUnsignedLong",
	"PyLong_FromUnsignedLongLong", "PyLong_FromVoidPtr", "PyObject_CallMethod", "PyObject_Calloc", "PyObject_Free",
	"PyObject_Malloc", "PyObject_Realloc", "Py_FatalError", "_Py_Dealloc", "_Py_NoneStruct",
}

// True when the link of the current program includes the C-API shim, so append_link_flags exports CFFI_SHIM_EXPORTS.
cffi_shim_active: bool

Ext_Lib_Flags :: struct {
	cflags: []string,
	libs:   []string,
}

// Resolve compile and link flags for `pkg_name` via `pkg-config`, falling back to Homebrew opt prefixes and `fallback_libs`.
ext_resolve_pkg_flags :: proc(pkg_name: string, fallback_libs: []string, homebrew_pkg := "") -> Ext_Lib_Flags {
	res := Ext_Lib_Flags{}
	if state, out, _, err := os.process_exec(os.Process_Desc{command = {"pkg-config", "--cflags", pkg_name}}, context.allocator); err == nil && state.exit_code == 0 {
		text := strings.trim_space(string(out))
		if text != "" {
			res.cflags = strings.fields(text)
		}
	}
	if state, out, _, err := os.process_exec(os.Process_Desc{command = {"pkg-config", "--libs", pkg_name}}, context.allocator); err == nil && state.exit_code == 0 {
		text := strings.trim_space(string(out))
		if text != "" {
			res.libs = strings.fields(text)
		}
	}
	if len(res.libs) == 0 {
		cflags := make([dynamic]string)
		append(&cflags, ..res.cflags)
		libs := make([dynamic]string)
		if homebrew_pkg != "" {
			prefixes := [?]string{"/opt/homebrew/opt", "/usr/local/opt"}
			for pfx in prefixes {
				inc := fmt.aprintf("%s/%s/include", pfx, homebrew_pkg)
				lib := fmt.aprintf("%s/%s/lib", pfx, homebrew_pkg)
				has_inc := os.is_dir(inc)
				has_lib := os.is_dir(lib)
				if has_inc && len(cflags) == 0 {
					append(&cflags, strings.concatenate({"-I", inc}))
				}
				if has_lib {
					append(&libs, strings.concatenate({"-L", lib}))
				}
				if has_inc || has_lib {
					break
				}
			}
		}
		append(&libs, ..fallback_libs)
		res.cflags = cflags[:]
		res.libs = libs[:]
	}
	when ODIN_OS != .Darwin && ODIN_OS != .Windows {
		if pkg_name == "libffi" {
			has_dl := false
			for l in res.libs {
				if l == "-ldl" { has_dl = true; break }
			}
			if !has_dl {
				libs := make([dynamic]string, 0, len(res.libs) + 1)
				append(&libs, ..res.libs)
				append(&libs, "-ldl")
				res.libs = libs[:]
			}
		}
	}
	return res
}

// Core VM + post-prune referenced native-core runtime units (and their transitive link dependencies),
// returned in deterministic RT_UNITS order. Unreferenced rt_core_*.c units are never compiled, cached, or linked.
rt_active_units :: proc() -> [dynamic]Rt_Unit {
	n := len(RT_UNITS)
	need := make([]bool, n, context.temp_allocator)
	by_name := make(map[string]int, n, context.temp_allocator)
	for u, i in RT_UNITS {
		by_name[u.name] = i
		if len(u.native_mods) == 0 {
			need[i] = true
			continue
		}
		if em_rt_units_extra[u.name] {
			need[i] = true
			continue
		}
		for m in u.native_mods {
			if em_native_mods[m] {
				need[i] = true
				break
			}
		}
	}
	for ext in EXT_RT_UNITS {
		if em_native_mods[ext.native_mod] {
			for dep in ext.unit_deps {
				if di, ok := by_name[dep]; ok {
					need[di] = true
				}
			}
		}
	}
	for {
		changed := false
		for u, i in RT_UNITS {
			if !need[i] {
				continue
			}
			for dep in u.unit_deps {
				if di, ok := by_name[dep]; ok && !need[di] {
					need[di] = true
					changed = true
				}
			}
		}
		if !changed {
			break
		}
	}
	active := make([dynamic]Rt_Unit, 0, n)
	for u, i in RT_UNITS {
		if need[i] {
			append(&active, u)
		}
	}
	return active
}

// External-library runtime units actually imported by the current program.
ext_active_units :: proc() -> [dynamic]Ext_Rt_Unit {
	active := make([dynamic]Ext_Rt_Unit)
	for ext in EXT_RT_UNITS {
		if em_native_mods[ext.native_mod] {
			append(&active, ext)
		}
	}
	return active
}

// $CANOPY_CACHE_DIR, else the user's cache folder of the platform plus `canopy`:
//   macOS ~/Library/Caches/canopy, Linux $XDG_CACHE_HOME/canopy or ~/.cache/canopy, Windows %LocalAppData%\canopy.
rt_cache_dir :: proc() -> (dir: string, ok: bool) {
	if env, found := os.lookup_env("CANOPY_CACHE_DIR", context.allocator); found && env != "" {
		return env, true
	}
	base, err := os.user_cache_dir(context.allocator)
	if err != nil || base == "" {
		return "", false
	}
	return strings.concatenate({base, "/canopy"}), true
}

// The file that the command `cc` runs: a name with a slash as it is, a bare name searched along $PATH.
rt_find_cc :: proc(cc: string) -> (path: string, ok: bool) {
	if strings.contains_rune(cc, '/') {
		return cc, os.is_file(cc)
	}
	path_env, found := os.lookup_env("PATH", context.allocator)
	if !found {
		return "", false
	}
	when ODIN_OS == .Windows {
		sep := ";"
	} else {
		sep := ":"
	}
	for dir in strings.split(path_env, sep) {
		candidate := strings.concatenate({dir if dir != "" else ".", "/", cc})
		if os.is_file(candidate) {
			return candidate, true
		}
	}
	return "", false
}

// stdout and stderr text of `cc <arg>`.
rt_cc_query :: proc(cc: string, arg: string) -> (text: string, ok: bool) {
	command := []string{cc, arg}
	state, out, err_text, err := os.process_exec(os.Process_Desc{command = command}, context.allocator)
	if err != nil || state.exit_code != 0 {
		return "", false
	}
	return strings.concatenate({string(out), "\n", string(err_text)}), true
}

// A field of the hashed text: its length first, so two different lists of fields never hash the same.
rt_hash_field :: proc(ctx: ^sha2.Context_256, text: string) {
	n := u64(len(text))
	size: [8]byte
	for i in 0 ..< 8 {
		size[i] = byte(n >> (8 * u32(i)))
	}
	sha2.update(ctx, size[:])
	sha2.update(ctx, transmute([]byte)text)
}

// Read the exact bytes of one runtime file, either from the embedded table or from `rt_dir` on disk.
rt_file_bytes :: proc(name: string, rt_dir: string, embedded: bool) -> (data: []byte, ok: bool) {
	if embedded {
		for f in RUNTIME_FILES {
			if f.name == name {
				return f.data, true
			}
		}
		return nil, false
	}
	path := strings.concatenate({rt_dir, "/", name})
	bytes, err := os.read_entire_file(path, context.allocator)
	if err != nil {
		return nil, false
	}
	return bytes, true
}

cc_fp_cache_cc: string
cc_fp_cache_val: string
cc_fp_cache_ok: bool
cc_fp_cache_caps: Cc_Caps
cc_fp_cache_valid: bool

cc_probe_compile_flag :: proc(cc: string, tmp: string, flags: []string, check_opt_size: bool) -> bool {
	src_path := fmt.tprintf("%s/cap.c", tmp)
	obj_path := fmt.tprintf("%s/cap.o", tmp)
	src := "#ifndef __OPTIMIZE_SIZE__\n#error canopy_no_opt_size\n#endif\nint canopy_cap_probe(void) { return 0; }\n" if check_opt_size else "int canopy_cap_probe(void) { return 0; }\n"
	if os.write_entire_file(src_path, transmute([]byte)src) != nil {
		return false
	}
	_ = os.remove(obj_path)
	cmd := make([dynamic]string, 0, len(flags) + 6, context.temp_allocator)
	append(&cmd, cc, "-std=c11")
	append(&cmd, ..flags)
	append(&cmd, "-c", src_path, "-o", obj_path)
	state, _, _, err := os.process_exec(os.Process_Desc{command = cmd[:]}, context.temp_allocator)
	return err == nil && state.exit_code == 0 && os.is_file(obj_path)
}

cc_probe_caps :: proc(cc: string, is_clang: bool) -> Cc_Caps {
	caps := Cc_Caps{is_clang = is_clang}
	tmp, tmp_err := os.make_directory_temp("", "canopy-cccap-*", context.temp_allocator)
	if tmp_err != nil {
		return caps
	}
	defer os.remove_all(tmp)

	// Fast common case (Clang / GCC 12+): probe -Oz and -fvisibility=hidden together in 1 subprocess.
	if cc_probe_compile_flag(cc, tmp, {"-Oz", "-fvisibility=hidden"}, is_clang) {
		caps.has_oz = true
		caps.has_os = true
		caps.has_hidden = true
	} else {
		caps.has_oz = cc_probe_compile_flag(cc, tmp, {"-Oz"}, is_clang)
		if caps.has_oz {
			caps.has_os = true
		} else {
			caps.has_os = cc_probe_compile_flag(cc, tmp, {"-Os"}, is_clang)
		}
		caps.has_hidden = cc_probe_compile_flag(cc, tmp, {"-fvisibility=hidden"}, false)
	}

	when ODIN_OS != .Darwin && ODIN_OS != .Windows {
		main_path := fmt.tprintf("%s/icf.c", tmp)
		bin_path := fmt.tprintf("%s/icf.bin", tmp)
		if os.write_entire_file(main_path, transmute([]byte)"int main(void) { return 0; }\n") == nil {
			state, _, _, err := os.process_exec(
				os.Process_Desc{command = {cc, "-std=c11", "-Wl,--icf=safe", main_path, "-o", bin_path}},
				context.temp_allocator,
			)
			caps.has_icf_safe = err == nil && state.exit_code == 0 && os.is_file(bin_path)
		}
	}
	return caps
}

cc_caps_encode :: proc(caps: Cc_Caps) -> string {
	buf: [5]byte
	buf[0] = '1' if caps.is_clang else '0'
	buf[1] = '1' if caps.has_oz else '0'
	buf[2] = '1' if caps.has_os else '0'
	buf[3] = '1' if caps.has_hidden else '0'
	buf[4] = '1' if caps.has_icf_safe else '0'
	return strings.clone(string(buf[:]), context.temp_allocator)
}

cc_caps_decode :: proc(s: string) -> (caps: Cc_Caps, ok: bool) {
	if len(s) != 5 {
		return caps, false
	}
	for i in 0 ..< 5 {
		if s[i] != '0' && s[i] != '1' {
			return caps, false
		}
	}
	caps.is_clang = s[0] == '1'
	caps.has_oz = s[1] == '1'
	caps.has_os = s[2] == '1'
	caps.has_hidden = s[3] == '1'
	caps.has_icf_safe = s[4] == '1'
	return caps, true
}

// Key for disk-caching `cc_fingerprint`: resolved compiler path, binary size/mtime, relevant env vars,
// and on macOS the active Xcode/CommandLineTools clang binary behind `/usr/bin/*` xcrun shims.
cc_fp_meta_key :: proc(cc_path: string, info: os.File_Info) -> string {
	ctx: sha2.Context_256
	sha2.init_256(&ctx)
	rt_hash_field(&ctx, RT_CACHE_FORMAT)
	rt_hash_field(&ctx, "ccfp")
	rt_hash_field(&ctx, cc_path)
	rt_hash_field(&ctx, fmt.tprintf("%d %d", info.size, time.to_unix_nanoseconds(info.modification_time)))
	for name in RT_CC_ENV {
		value, set := os.lookup_env(name, context.temp_allocator)
		rt_hash_field(&ctx, fmt.tprintf("%s=%s (%v)", name, value, set))
	}
	when ODIN_OS == .Darwin {
		if strings.has_prefix(cc_path, "/usr/bin/") {
			dev_dir := ""
			if env_dev, ok := os.lookup_env("DEVELOPER_DIR", context.temp_allocator); ok && env_dev != "" {
				dev_dir = env_dev
			} else if link, lerr := os.read_link("/var/db/xcode_select_link", context.temp_allocator); lerr == nil && link != "" {
				dev_dir = link
			} else {
				dev_dir = "/Library/Developer/CommandLineTools"
			}
			rt_hash_field(&ctx, dev_dir)
			clang_candidates := [2]string {
				fmt.tprintf("%s/usr/bin/clang", dev_dir),
				fmt.tprintf("%s/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang", dev_dir),
			}
			for cand in clang_candidates {
				if cinfo, cerr := os.stat(cand, context.temp_allocator); cerr == nil {
					rt_hash_field(&ctx, cand)
					rt_hash_field(&ctx, fmt.tprintf("%d %d", cinfo.size, time.to_unix_nanoseconds(cinfo.modification_time)))
					break
				}
			}
		}
	}
	digest: [32]byte
	sha2.final(&ctx, digest[:])
	return rt_hex(digest[:16])
}

// Hash of the C compiler and environment variables that steer it (resolved path, size, mtime, `--version`,
// `-dumpmachine`, RT_CC_ENV). Memoized per compiler invocation and cached on disk in `cache_dir` so
// incremental builds avoid spawning `cc --version` and `cc -dumpmachine` on every invocation.
// Runtime source bytes are hashed per-TU by rt_unit_cache_key and tu_cache_key.
cc_fingerprint :: proc(cc: string) -> (fp: string, ok: bool) {
	if cc_fp_cache_valid && cc_fp_cache_cc == cc {
		return cc_fp_cache_val, cc_fp_cache_ok
	}
	cc_path, found := rt_find_cc(cc)
	if !found {
		cc_fp_cache_cc, cc_fp_cache_val, cc_fp_cache_ok, cc_fp_cache_caps, cc_fp_cache_valid = cc, "", false, {}, true
		return "", false
	}
	info, stat_err := os.stat(cc_path, context.allocator)
	if stat_err != nil {
		cc_fp_cache_cc, cc_fp_cache_val, cc_fp_cache_ok, cc_fp_cache_caps, cc_fp_cache_valid = cc, "", false, {}, true
		return "", false
	}

	cache_dir, has_cache := rt_cache_dir()
	fp_path := ""
	if has_cache && cache_dir != "" {
		meta_key := cc_fp_meta_key(cc_path, info)
		fp_path = fmt.tprintf("%s/ccfp-%s.fp", cache_dir, meta_key)
		if raw, rerr := os.read_entire_file(fp_path, context.temp_allocator); rerr == nil {
			text := strings.trim_space(string(raw))
			if len(text) == 70 && text[64] == ' ' {
				valid_hex := true
				for i in 0 ..< 64 {
					c := text[i]
					if !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) {
						valid_hex = false
						break
					}
				}
				if caps, caps_ok := cc_caps_decode(text[65:70]); valid_hex && caps_ok {
					res := strings.clone(text[:64])
					cc_fp_cache_cc, cc_fp_cache_val, cc_fp_cache_ok, cc_fp_cache_caps, cc_fp_cache_valid = cc, res, true, caps, true
					return res, true
				}
			}
		}
	}

	version, v_ok := rt_cc_query(cc, "--version")
	machine, m_ok := rt_cc_query(cc, "-dumpmachine")
	if !v_ok || !m_ok {
		cc_fp_cache_cc, cc_fp_cache_val, cc_fp_cache_ok, cc_fp_cache_caps, cc_fp_cache_valid = cc, "", false, {}, true
		return "", false
	}
	ctx: sha2.Context_256
	sha2.init_256(&ctx)
	rt_hash_field(&ctx, cc_path)
	rt_hash_field(&ctx, fmt.tprintf("%d %d", info.size, time.to_unix_nanoseconds(info.modification_time)))
	rt_hash_field(&ctx, version)
	rt_hash_field(&ctx, machine)
	for name in RT_CC_ENV {
		value, set := os.lookup_env(name, context.allocator)
		rt_hash_field(&ctx, fmt.tprintf("%s=%s (%v)", name, value, set))
	}
	digest: [32]byte
	sha2.final(&ctx, digest[:])
	res := rt_hex(digest[:])
	is_clang := strings.contains(version, "clang")
	caps := cc_probe_caps(cc, is_clang)
	cc_fp_cache_cc, cc_fp_cache_val, cc_fp_cache_ok, cc_fp_cache_caps, cc_fp_cache_valid = cc, res, true, caps, true

	if fp_path != "" {
		if os.is_dir(cache_dir) || os.make_directory_all(cache_dir, os.Permissions{.Read_User, .Write_User, .Execute_User}) == nil {
			tmp_fp := fmt.tprintf("%s/.tmp-ccfp-%d.fp", cache_dir, os.get_pid())
			payload := fmt.tprintf("%s %s\n", res, cc_caps_encode(caps))
			if os.write_entire_file(tmp_fp, transmute([]byte)payload) == nil {
				if os.rename(tmp_fp, fp_path) != nil {
					_ = os.remove(tmp_fp)
				}
			} else {
				_ = os.remove(tmp_fp)
			}
		}
	}
	return res, true
}

cc_caps :: proc(cc: string) -> Cc_Caps {
	if _, ok := cc_fingerprint(cc); !ok {
		return cc_probe_caps(cc, false)
	}
	return cc_fp_cache_caps
}

cc_is_clang :: proc(cc: string) -> bool {
	if _, ok := cc_fingerprint(cc); !ok {
		return false
	}
	return cc_fp_cache_caps.is_clang
}

// Pre-initialize the common SHA-256 prefix for all generated TU cache keys (`RT_CACHE_FORMAT`, "tu", fp, flags, rt.h).
tu_cache_key_init :: proc(fp, rt_dir: string, embedded: bool, flags: []string) -> (ctx: sha2.Context_256, ok: bool) {
	rt_h, h_ok := rt_file_bytes("rt.h", rt_dir, embedded)
	if !h_ok {
		return ctx, false
	}
	sha2.init_256(&ctx)
	rt_hash_field(&ctx, RT_CACHE_FORMAT)
	rt_hash_field(&ctx, "tu")
	rt_hash_field(&ctx, fp)
	for flag in flags {
		rt_hash_field(&ctx, flag)
	}
	rt_hash_field(&ctx, "rt.h")
	rt_hash_field(&ctx, string(rt_h))
	return ctx, true
}

// Finalize a TU cache key from a pre-initialized prefix context and the unit's C text.
tu_cache_key_finish :: proc(base_ctx: sha2.Context_256, text: string) -> string {
	ctx := base_ctx
	rt_hash_field(&ctx, text)
	digest: [32]byte
	sha2.final(&ctx, digest[:])
	return rt_hex(digest[:16])
}


// Cache key for one standalone runtime translation unit (`rt-...`) using pre-loaded rt.h and rt_internal.h bytes.
rt_unit_cache_key_with_headers :: proc(
	fp, rt_dir: string,
	embedded: bool,
	flags: []string,
	unit: Rt_Unit,
	rt_h, rt_ih: []byte,
) -> (key: string, ok: bool) {
	ctx: sha2.Context_256
	sha2.init_256(&ctx)
	rt_hash_field(&ctx, RT_CACHE_FORMAT)
	rt_hash_field(&ctx, "rt")
	rt_hash_field(&ctx, unit.name)
	rt_hash_field(&ctx, fp)
	for flag in flags {
		rt_hash_field(&ctx, flag)
	}
	rt_hash_field(&ctx, "rt.h")
	rt_hash_field(&ctx, string(rt_h))
	rt_hash_field(&ctx, "rt_internal.h")
	rt_hash_field(&ctx, string(rt_ih))
	for dep in unit.deps {
		data, d_ok := rt_file_bytes(dep, rt_dir, embedded)
		if !d_ok {
			return "", false
		}
		rt_hash_field(&ctx, dep)
		rt_hash_field(&ctx, string(data))
	}
	digest: [32]byte
	sha2.final(&ctx, digest[:])
	return rt_hex(digest[:16]), true
}


// O(1) lookup index over the files in the cache folder, keyed by `<kind>-<key>`.
Cache_Entry :: struct {
	name:  string,
	mtime: time.Time,
}
Cache_Index :: map[string][dynamic]Cache_Entry

cache_index_build :: proc(dir: string) -> Cache_Index {
	idx := make(Cache_Index)
	infos, err := os.read_directory_by_path(dir, -1, context.allocator)
	if err != nil {
		return idx
	}
	for fi in infos {
		name := fi.name
		if !strings.has_suffix(name, ".o") && !strings.has_suffix(name, ".a") {
			continue
		}
		d1 := strings.index_byte(name, '-')
		d2 := strings.last_index_byte(name, '-')
		if d1 <= 0 || d2 <= d1 + 1 {
			continue
		}
		prefix_key := name[:d2]
		if prefix_key not_in idx {
			idx[prefix_key] = make([dynamic]Cache_Entry, 0, 1)
		}
		list := &idx[prefix_key]
		append(list, Cache_Entry{name = name, mtime = fi.modification_time})
	}
	return idx
}


// Remove all but the newest `keep` of `entries`, skipping entries touched within `CACHE_PRUNE_GRACE`
// so concurrent canopy processes linking cached objects in-place never see an active file unlinked.
cache_trim :: proc(dir: string, entries: []os.File_Info, keep: int) {
	if len(entries) <= keep {
		return
	}
	slice.sort_by(entries, proc(a, b: os.File_Info) -> bool {
		return time.to_unix_nanoseconds(a.modification_time) > time.to_unix_nanoseconds(b.modification_time)
	})
	for fi in entries[keep:] {
		if time.since(fi.modification_time) < CACHE_PRUNE_GRACE {
			continue
		}
		_ = os.remove(strings.concatenate({dir, "/", fi.name}))
	}
}

rt_hex :: proc(digest: []byte) -> string {
	digits := "0123456789abcdef"
	b := make([]byte, len(digest) * 2)
	for v, i in digest {
		b[i * 2] = digits[v >> 4]
		b[i * 2 + 1] = digits[v & 15]
	}
	return string(b)
}

rt_sha256_hex :: proc(data: []byte) -> string {
	ctx: sha2.Context_256
	sha2.init_256(&ctx)
	sha2.update(&ctx, data)
	digest: [32]byte
	sha2.final(&ctx, digest[:])
	return rt_hex(digest[:])
}

// Lookup `<kind>-<key>-<hash><ext>` in the pre-built read-only `index` (thread-safe).
// Verifies integrity against the filename SHA-256 and returns the immutable cached file path
// directly so callers can link without copying the object into a temp directory.
cache_lookup_path_indexed :: proc(
	dir: string,
	index: ^Cache_Index,
	kind, key: string,
	ext := ".o",
) -> (path: string, ok: bool) {
	prefix_key := fmt.tprintf("%s-%s", kind, key)
	candidates, found := index[prefix_key]
	if !found {
		return "", false
	}
	prefix_len := len(prefix_key) + 1 // `<kind>-<key>-`
	ext_len := len(ext)
	for entry in candidates {
		name := entry.name
		if !strings.has_suffix(name, ext) || len(name) <= prefix_len + ext_len {
			continue
		}
		want := name[prefix_len:len(name) - ext_len]
		full := fmt.tprintf("%s/%s", dir, name)
		data, read_err := os.read_entire_file(full, context.temp_allocator)
		if read_err == nil && len(data) > 0 && len(want) == 64 && rt_sha256_hex(data) == want {
			if time.since(entry.mtime) > 30 * time.Second {
				now := time.now()
				_ = os.change_times(full, now, now)
			}
			return strings.clone(full, context.allocator), true
		}
		_ = os.remove(full)
	}
	return "", false
}

rta_cache_key :: proc(fp: string, rt_keys: []string) -> string {
	ctx: sha2.Context_256
	sha2.init_256(&ctx)
	rt_hash_field(&ctx, RT_CACHE_FORMAT)
	rt_hash_field(&ctx, "rta")
	rt_hash_field(&ctx, fp)
	for k in rt_keys {
		rt_hash_field(&ctx, k)
	}
	digest: [32]byte
	sha2.final(&ctx, digest[:])
	return rt_hex(digest[:16])
}

pch_cache_key :: proc(fp: string, flags: []string, single_threaded: bool, rt_h: []byte) -> string {
	ctx: sha2.Context_256
	sha2.init_256(&ctx)
	rt_hash_field(&ctx, RT_CACHE_FORMAT)
	rt_hash_field(&ctx, "pch")
	rt_hash_field(&ctx, fp)
	for flag in flags {
		rt_hash_field(&ctx, flag)
	}
	rt_hash_field(&ctx, "st=1" if single_threaded else "st=0")
	rt_hash_field(&ctx, "rt.h")
	rt_hash_field(&ctx, string(rt_h))
	digest: [32]byte
	sha2.final(&ctx, digest[:])
	return rt_hex(digest[:16])
}

// Build or reuse a Clang precompiled header for `rt.h` in `cache_dir`.
// Stores the stable input header alongside the `.pch` so Clang's embedded header-path check stays valid across runs.
cache_ensure_rt_pch :: proc(
	opts: Options,
	cache_dir, fp: string,
	flags: []string,
	rt_h: []byte,
	single_threaded: bool,
) -> (pch_path: string, ok: bool) {
	key := pch_cache_key(fp, flags, single_threaded, rt_h)
	hdr_path := fmt.aprintf("%s/pch-%s.h", cache_dir, key)
	pch_path = fmt.aprintf("%s/pch-%s.pch", cache_dir, key)
	if os.is_file(pch_path) && os.is_file(hdr_path) {
		return pch_path, true
	}
	if !os.is_dir(cache_dir) {
		if os.make_directory_all(cache_dir, os.Permissions{.Read_User, .Write_User, .Execute_User}) != nil && !os.is_dir(cache_dir) {
			return "", false
		}
	}
	if !os.is_file(hdr_path) {
		tmp_hdr := fmt.tprintf("%s/.tmp-pch-%s-%d.h", cache_dir, key, os.get_pid())
		if os.write_entire_file(tmp_hdr, rt_h) != nil {
			_ = os.remove(tmp_hdr)
			return "", false
		}
		if os.rename(tmp_hdr, hdr_path) != nil {
			_ = os.remove(tmp_hdr)
			if !os.is_file(hdr_path) {
				return "", false
			}
		}
	}
	tmp_pch := fmt.tprintf("%s/.tmp-pch-%s-%d.pch", cache_dir, key, os.get_pid())
	cmd := make([dynamic]string, 0, 16, context.temp_allocator)
	append(&cmd, opts.cc)
	for flag in flags {
		if flag != "-c" {
			append(&cmd, flag)
		}
	}
	if single_threaded {
		append(&cmd, "-DRT_SINGLE_THREADED=1")
	}
	append(&cmd, "-x", "c-header", hdr_path, "-I", cache_dir, "-o", tmp_pch)
	state, _, _, err := os.process_exec(os.Process_Desc{command = cmd[:]}, context.temp_allocator)
	if err != nil || state.exit_code != 0 || !os.is_file(tmp_pch) {
		_ = os.remove(tmp_pch)
		return "", false
	}
	if os.rename(tmp_pch, pch_path) != nil {
		_ = os.remove(tmp_pch)
		if !os.is_file(pch_path) {
			return "", false
		}
	}
	return pch_path, true
}


// Keep the newest RT_CACHE_KEEP runtime entries and the newest TU_CACHE_KEEP module entries; remove temporary files
// that a crashed run left more than a day ago.
cache_prune :: proc(dir: string) {
	infos, err := os.read_directory_by_path(dir, -1, context.allocator)
	if err != nil {
		return
	}
	runtime_entries := make([dynamic]os.File_Info)
	archive_entries := make([dynamic]os.File_Info)
	module_entries := make([dynamic]os.File_Info)
	probe_entries := make([dynamic]os.File_Info)
	pch_entries := make([dynamic]os.File_Info)
	ccfp_entries := make([dynamic]os.File_Info)
	for fi in infos {
		switch {
		case strings.has_prefix(fi.name, "rt-") && strings.has_suffix(fi.name, ".o"):
			append(&runtime_entries, fi)
		case strings.has_prefix(fi.name, "rta-") && strings.has_suffix(fi.name, ".a"):
			append(&archive_entries, fi)
		case strings.has_prefix(fi.name, "tu-") && strings.has_suffix(fi.name, ".o"):
			append(&module_entries, fi)
		case strings.has_prefix(fi.name, "ext-") && strings.has_suffix(fi.name, ".probe"):
			append(&probe_entries, fi)
		case strings.has_prefix(fi.name, "pch-") && strings.has_suffix(fi.name, ".pch"):
			append(&pch_entries, fi)
		case strings.has_prefix(fi.name, "ccfp-") && strings.has_suffix(fi.name, ".fp"):
			append(&ccfp_entries, fi)
		case strings.has_prefix(fi.name, ".tmp-") && time.since(fi.modification_time) > 24 * time.Hour:
			_ = os.remove(strings.concatenate({dir, "/", fi.name}))
		}
	}
	cache_trim(dir, runtime_entries[:], RT_CACHE_KEEP)
	cache_trim(dir, archive_entries[:], RT_CACHE_KEEP)
	cache_trim(dir, module_entries[:], TU_CACHE_KEEP)
	cache_trim(dir, probe_entries[:], EXT_PROBE_CACHE_KEEP)
	cache_trim(dir, ccfp_entries[:], CCFP_CACHE_KEEP)
	if len(pch_entries) > PCH_CACHE_KEEP {
		slice.sort_by(pch_entries[:], proc(a, b: os.File_Info) -> bool {
			return time.to_unix_nanoseconds(a.modification_time) > time.to_unix_nanoseconds(b.modification_time)
		})
		for fi in pch_entries[PCH_CACHE_KEEP:] {
			if time.since(fi.modification_time) < CACHE_PRUNE_GRACE {
				continue
			}
			_ = os.remove(strings.concatenate({dir, "/", fi.name}))
			stem := fi.name[:len(fi.name) - len(".pch")]
			_ = os.remove(strings.concatenate({dir, "/", stem, ".h"}))
		}
	}
}

// Store `file_path` as `<kind>-<key>-<sha256><ext>` in `dir`. Silent on every failure.
// Safe to call concurrently when `dir` already exists and distinct `salt` values are provided.
cache_store :: proc(dir, kind, key, file_path: string, salt := 0, ext := ".o") {
	data, read_err := os.read_entire_file(file_path, context.temp_allocator)
	if read_err != nil || len(data) == 0 {
		return
	}
	name := fmt.tprintf("%s-%s-%s%s", kind, key, rt_sha256_hex(data), ext)
	final := fmt.tprintf("%s/%s", dir, name)
	if os.exists(final) {
		return
	}
	if !os.is_dir(dir) {
		if os.make_directory_all(dir, os.Permissions{.Read_User, .Write_User, .Execute_User}) != nil && !os.is_dir(dir) {
			return
		}
	}
	temp := fmt.tprintf("%s/.tmp-%s-%s-%d-%d", dir, kind, key, os.get_pid(), salt)
	if os.write_entire_file(temp, data) != nil {
		_ = os.remove(temp)
		return
	}
	if os.rename(temp, final) != nil {
		_ = os.remove(temp)
	}
}

Cache_Store_Ctx :: struct {
	dir:           string,
	jobs:          []Cc_Job,
	indices:       []int,
	kind_override: string,
}

cache_store_worker :: proc(worker_id: int, start: int, end: int, user_data: rawptr) {
	_ = worker_id
	ctx := (^Cache_Store_Ctx)(user_data)
	for i in start ..< end {
		ji := ctx.indices[i]
		job := ctx.jobs[ji]
		kind := ctx.kind_override if ctx.kind_override != "" else ("rt" if job.module < 0 else "tu")
		cache_store(ctx.dir, kind, job.key, job.object, ji)
	}
}

// Store every succeeded job with a non-empty cache key in parallel, then prune the cache once.
cache_store_batch :: proc(dir: string, jobs: []Cc_Job, kind_override := "") {
	indices := make([dynamic]int, 0, len(jobs))
	for job, i in jobs {
		if job.ok && job.key != "" {
			append(&indices, i)
		}
	}
	if len(indices) == 0 {
		return
	}
	if !os.is_dir(dir) {
		_ = os.make_directory_all(dir, os.Permissions{.Read_User, .Write_User, .Execute_User})
	}
	ctx := Cache_Store_Ctx {
		dir           = dir,
		jobs          = jobs,
		indices       = indices[:],
		kind_override = kind_override,
	}
	par_for(len(indices), 2, 1, .Stage, &ctx, cache_store_worker)
	par_reset_stage()
	cache_prune(dir)
}