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

RT_CACHE_FORMAT :: "canopy-object-4" // bump whenever object layout or key semantics change
RT_CACHE_KEEP :: 256 // pruning keeps the newest 256 runtime subsystem entries (`rt-...`)
TU_CACHE_KEEP :: 2048 // and the newest 2048 module entries (`tu-...`); a hit makes an entry the newest

// The flags of the runtime and module compiles. The compile command and the cache key both use this list, so they
// cannot differ. On ELF platforms (Linux/BSD), -ffunction-sections and -fdata-sections pair with -Wl,--gc-sections
// at link time; Mach-O dead-strips by subsection symbols automatically with -Wl,-dead_strip.
when ODIN_OS == .Darwin || ODIN_OS == .Windows {
	RT_CC_FLAGS := [?]string{"-std=c11", "-O2", "-c"}
} else {
	RT_CC_FLAGS := [?]string{"-std=c11", "-O2", "-ffunction-sections", "-fdata-sections", "-c"}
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
Rt_Unit :: struct {
	name: string,
	src:  string,
	deps: []string,
}

RT_UNITS := [?]Rt_Unit {
	{"rt_base", "rt_base.c", {"rt_base.c"}},
	{"rt_gc", "rt_gc.c", {"rt_gc.c", "rt_gc_alloc.inc", "rt_gc_mark.inc", "rt_gc_sweep.inc"}},
	{"rt_unicode", "rt_unicode.c", {"rt_unicode.c", "unicode_tables.h"}},
	{"rt_codecs", "rt_codecs.c", {"rt_codecs.c", "codec_tables.h"}},
	{"rt_str", "rt_str.c", {"rt_str.c", "rt_str.inc"}},
	{"rt_big", "rt_big.c", {"rt_big.c", "rt_big.inc"}},
	{"rt_cont", "rt_cont.c", {"rt_cont.c", "rt_cont.inc"}},
	{"rt_val", "rt_val.c", {"rt_val.c", "rt_val.inc"}},
	{"rt_set", "rt_set.c", {"rt_set.c", "rt_set.inc"}},
	{"rt_bytes", "rt_bytes.c", {"rt_bytes.c", "rt_bytes.inc"}},
	{"rt_complex", "rt_complex.c", {"rt_complex.c", "rt_complex.inc"}},
	{"rt_meth", "rt_meth.c", {"rt_meth.c", "rt_dunder.inc", "rt_meth.inc"}},
	{"rt_obj", "rt_obj.c", {"rt_obj.c", "rt_attrnames.inc", "rt_name_cls.inc", "rt_shape.inc", "rt_inst.inc", "rt_call.inc", "rt_ic.inc", "rt_sig.inc", "rt_descr.inc", "rt_suggest.inc", "rt_dirnames.inc"}},
	{"rt_cls", "rt_cls.c", {"rt_cls.c", "rt_payload.inc", "rt_cls.inc"}},
	{"rt_exc", "rt_exc.c", {"rt_exc.c", "rt_exc.inc"}},
	{"rt_fmt", "rt_fmt.c", {"rt_fmt.c", "rt_fmt.inc", "rt_format.inc"}},
	{"rt_iterfn", "rt_iterfn.c", {"rt_iterfn.c", "rt_iterfn.inc", "rt_unpack.inc", "rt_f3.inc"}},
	{"rt_gen", "rt_gen.c", {"rt_gen.c", "rt_gen.inc"}},
	{"rt_math", "rt_math.c", {"rt_math.c", "rt_math.inc"}},
	{"rt_tstr", "rt_tstr.c", {"rt_tstr.c", "rt_tstr.inc"}},
	{"rt_core", "rt_core.c", {"rt_core.c", "rt_core.inc"}},
	{"rt_core_random", "rt_core_random.c", {"rt_core_random.c", "rt_core_random.inc"}},
	{"rt_core_itertools", "rt_core_itertools.c", {"rt_core_itertools.c", "rt_core_itertools.inc"}},
	{"rt_core_sys", "rt_core_sys.c", {"rt_core_sys.c", "rt_core_sys.inc"}},
	{"rt_core_posix", "rt_core_posix.c", {"rt_core_posix.c", "rt_core_posix_fs.inc", "rt_core_posix.inc"}},
	{"rt_core_io", "rt_core_io.c", {"rt_core_io.c", "rt_core_io.inc"}},
	{"rt_core_time", "rt_core_time.c", {"rt_core_time.c", "rt_core_time.inc"}},
	{"rt_core_thread", "rt_core_thread.c", {"rt_core_thread.c", "rt_core_thread.inc"}},
	{"rt_core_builtins", "rt_core_builtins.c", {"rt_core_builtins.c", "rt_core_builtins.inc"}},
	{"rt_core_bisect", "rt_core_bisect.c", {"rt_core_bisect.c", "rt_core_bisect.inc"}},
	{"rt_core_sha2", "rt_core_sha2.c", {"rt_core_sha2.c", "rt_core_sha2.inc"}},
	{"rt_core_operator", "rt_core_operator.c", {"rt_core_operator.c", "rt_core_operator.inc"}},
	{"rt_core_abc", "rt_core_abc.c", {"rt_core_abc.c", "rt_core_abc.inc"}},
	{"rt_core_genalias", "rt_core_genalias.c", {"rt_core_genalias.c", "rt_core_genalias.inc"}},
	{"rt_core_atexit", "rt_core_atexit.c", {"rt_core_atexit.c", "rt_core_atexit.inc"}},
	{"rt_core_gc", "rt_core_gc.c", {"rt_core_gc.c", "rt_core_gc.inc"}},
	{"rt_core_collections", "rt_core_collections.c", {"rt_core_collections.c", "rt_core_collections.inc"}},
	{"rt_core_sre", "rt_core_sre.c", {"rt_core_sre.c", "rt_core_sre.inc"}},
	{"rt_core_types", "rt_core_types.c", {"rt_core_types.c", "rt_core_types.inc"}},
	{"rt_core_codecs", "rt_core_codecs.c", {"rt_core_codecs.c", "rt_core_codecs.inc"}},
	{"rt_core_eval", "rt_core_eval.c", {"rt_core_eval.c", "rt_core_eval.inc", "rt_core_eval_ast.inc"}},
	{"rt_core_cmath", "rt_core_cmath.c", {"rt_core_cmath.c", "rt_core_cmath.inc"}},
	{"rt_core_contextvars", "rt_core_contextvars.c", {"rt_core_contextvars.c", "rt_core_contextvars.inc"}},
	{"rt_core_string", "rt_core_string.c", {"rt_core_string.c", "rt_core_string.inc"}},
	{"rt_core_imp", "rt_core_imp.c", {"rt_core_imp.c", "rt_core_imp.inc"}},
	{"rt_core_signal", "rt_core_signal.c", {"rt_core_signal.c", "rt_core_signal.inc"}},
	{"rt_core_opcode", "rt_core_opcode.c", {"rt_core_opcode.c", "rt_core_opcode.inc", "opcode_tables.h"}},
	{"rt_core_struct", "rt_core_struct.c", {"rt_core_struct.c", "rt_core_struct.inc"}},
	{"rt_core__typing", "rt_core__typing.c", {"rt_core__typing.c", "rt_core__typing.inc"}},
	{"rt_core_tokenize", "rt_core_tokenize.c", {"rt_core_tokenize.c", "rt_core_tokenize.inc"}},
	{"rt_core_unicodedata", "rt_core_unicodedata.c", {"rt_core_unicodedata.c", "rt_core_unicodedata.inc", "unicodedata_tables.h"}},
	{"rt_core_array", "rt_core_array.c", {"rt_core_array.c", "rt_core_array.inc"}},
	{"rt_core_warnings", "rt_core_warnings.c", {"rt_core_warnings.c", "rt_core_warnings.inc"}},
	{"rt_core_ast", "rt_core_ast.c", {"rt_core_ast.c", "rt_core_ast.inc"}},
	{"rt_core_marshal", "rt_core_marshal.c", {"rt_core_marshal.c", "rt_core_marshal.inc"}},
	{"rt_core_ctypes", "rt_core_ctypes.c", {"rt_core_ctypes.c", "rt_core_ctypes.inc"}},
	{"rt_core_select", "rt_core_select.c", {"rt_core_select.c", "rt_core_select.inc"}},
	{"rt_core_posixsubprocess", "rt_core_posixsubprocess.c", {"rt_core_posixsubprocess.c", "rt_core_posixsubprocess.inc"}},
	{"rt_core_termios", "rt_core_termios.c", {"rt_core_termios.c", "rt_core_termios.inc"}},
	{"rt_core_fcntl", "rt_core_fcntl.c", {"rt_core_fcntl.c", "rt_core_fcntl.inc"}},
	{"rt_core_socket", "rt_core_socket.c", {"rt_core_socket.c", "rt_core_socket.inc"}},
	{"rt_core_binascii", "rt_core_binascii.c", {"rt_core_binascii.c", "rt_core_binascii.inc"}},
	{"rt_core_scproxy", "rt_core_scproxy.c", {"rt_core_scproxy.c", "rt_core_scproxy.inc"}},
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
}

EXT_RT_UNITS := [?]Ext_Rt_Unit {
	{
		unit          = {"rt_core_sqlite3", "rt_core_sqlite3.c", {"rt_core_sqlite3.c", "rt_core_sqlite3.inc"}},
		native_mod    = "_sqlite3",
		define        = "CANOPY_WITH_SQLITE3",
		pkg_name      = "sqlite3",
		fallback_libs = {"-lsqlite3"},
	},
	{
		unit          = {"rt_core_pyexpat", "rt_core_pyexpat.c", {"rt_core_pyexpat.c", "rt_core_pyexpat.inc"}},
		native_mod    = "pyexpat",
		define        = "CANOPY_WITH_PYEXPAT",
		pkg_name      = "expat",
		fallback_libs = {"-lexpat"},
	},
	{
		unit          = {"rt_core_zlib", "rt_core_zlib.c", {"rt_core_zlib.c", "rt_core_zlib.inc"}},
		native_mod    = "zlib",
		define        = "CANOPY_WITH_ZLIB",
		pkg_name      = "zlib",
		fallback_libs = {"-lz"},
	},
	{
		unit          = {"rt_core_bz2", "rt_core_bz2.c", {"rt_core_bz2.c", "rt_core_bz2.inc"}},
		native_mod    = "_bz2",
		define        = "CANOPY_WITH_BZ2",
		pkg_name      = "bzip2",
		fallback_libs = {"-lbz2"},
	},
	{
		unit          = {"rt_core_lzma", "rt_core_lzma.c", {"rt_core_lzma.c", "rt_core_lzma.inc"}},
		native_mod    = "_lzma",
		define        = "CANOPY_WITH_LZMA",
		pkg_name      = "liblzma",
		fallback_libs = {"-llzma"},
		homebrew_pkg  = "xz",
	},
	{
		unit          = {"rt_core_ssl", "rt_core_ssl.c", {"rt_core_ssl.c", "rt_core_ssl.inc"}},
		native_mod    = "_ssl",
		define        = "CANOPY_WITH_SSL",
		pkg_name      = "openssl",
		fallback_libs = {"-lssl", "-lcrypto"},
		homebrew_pkg  = "openssl@3",
	},
	{
		unit          = {"rt_core_hashlib", "rt_core_hashlib.c", {"rt_core_hashlib.c", "rt_core_hashlib.inc"}},
		native_mod    = "_hashlib",
		define        = "CANOPY_WITH_HASHLIB",
		pkg_name      = "libcrypto",
		fallback_libs = {"-lcrypto"},
		homebrew_pkg  = "openssl@3",
	},
}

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
	return res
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

// Hash of the C compiler and environment variables that steer it (resolved path, size, mtime, `--version`,
// `-dumpmachine`, RT_CC_ENV). Runtime source bytes are hashed per-TU by rt_unit_cache_key and tu_cache_key.
cc_fingerprint :: proc(cc: string) -> (fp: string, ok: bool) {
	cc_path, found := rt_find_cc(cc)
	if !found {
		return "", false
	}
	info, stat_err := os.stat(cc_path, context.allocator)
	if stat_err != nil {
		return "", false
	}
	version, v_ok := rt_cc_query(cc, "--version")
	machine, m_ok := rt_cc_query(cc, "-dumpmachine")
	if !v_ok || !m_ok {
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
	return rt_hex(digest[:]), true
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

// Cache key for one generated Python module translation unit (`tu-...`). Generated C includes only rt.h.
tu_cache_key :: proc(fp, rt_dir: string, embedded: bool, flags: []string, text: string) -> (key: string, ok: bool) {
	base_ctx, init_ok := tu_cache_key_init(fp, rt_dir, embedded, flags)
	if !init_ok {
		return "", false
	}
	return tu_cache_key_finish(base_ctx, text), true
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

// Cache key for one standalone runtime translation unit (`rt-...`). Hashes rt.h, rt_internal.h, and the unit's deps.
rt_unit_cache_key :: proc(fp, rt_dir: string, embedded: bool, flags: []string, unit: Rt_Unit) -> (key: string, ok: bool) {
	rt_h, h_ok := rt_file_bytes("rt.h", rt_dir, embedded)
	rt_ih, ih_ok := rt_file_bytes("rt_internal.h", rt_dir, embedded)
	if !h_ok || !ih_ok {
		return "", false
	}
	return rt_unit_cache_key_with_headers(fp, rt_dir, embedded, flags, unit, rt_h, rt_ih)
}

// O(1) lookup index over the files in the cache folder, keyed by `<kind>-<key>`.
Cache_Index :: map[string][dynamic]string

cache_index_build :: proc(dir: string) -> Cache_Index {
	idx := make(Cache_Index)
	infos, err := os.read_directory_by_path(dir, -1, context.allocator)
	if err != nil {
		return idx
	}
	for fi in infos {
		name := fi.name
		if !strings.has_suffix(name, ".o") {
			continue
		}
		d1 := strings.index_byte(name, '-')
		d2 := strings.last_index_byte(name, '-')
		if d1 <= 0 || d2 <= d1 + 1 {
			continue
		}
		prefix_key := name[:d2]
		if prefix_key not_in idx {
			idx[prefix_key] = make([dynamic]string, 0, 1)
		}
		list := &idx[prefix_key]
		append(list, name)
	}
	return idx
}

// The names of the files in the cache folder (none when it cannot be read).
cache_names :: proc(dir: string) -> []string {
	infos, err := os.read_directory_by_path(dir, -1, context.allocator)
	if err != nil {
		return nil
	}
	names := make([]string, len(infos))
	for fi, i in infos {
		names[i] = fi.name
	}
	return names
}

// Remove all but the newest `keep` of `entries`.
cache_trim :: proc(dir: string, entries: []os.File_Info, keep: int) {
	if len(entries) <= keep {
		return
	}
	slice.sort_by(entries, proc(a, b: os.File_Info) -> bool {
		return time.to_unix_nanoseconds(a.modification_time) > time.to_unix_nanoseconds(b.modification_time)
	})
	for fi in entries[keep:] {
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

// Lookup `<kind>-<key>-<hash>.o` in the pre-built read-only `index` (thread-safe).
// Returned bytes are allocated with `allocator` (typically `context.temp_allocator`).
cache_lookup_indexed :: proc(
	dir: string,
	index: ^Cache_Index,
	kind, key: string,
	allocator := context.temp_allocator,
) -> (object: []byte, ok: bool) {
	prefix_key := fmt.tprintf("%s-%s", kind, key)
	candidates, found := index[prefix_key]
	if !found {
		return nil, false
	}
	prefix_len := len(prefix_key) + 1 // `<kind>-<key>-`
	for name in candidates {
		if len(name) <= prefix_len + 2 {
			continue
		}
		want := name[prefix_len:len(name) - 2]
		path := fmt.tprintf("%s/%s", dir, name)
		data, read_err := os.read_entire_file(path, allocator)
		if read_err == nil && len(data) > 0 && len(want) == 64 && rt_sha256_hex(data) == want {
			now := time.now()
			_ = os.change_times(path, now, now)
			return data, true
		}
		_ = os.remove(path)
	}
	return nil, false
}

// The bytes of the entry `<kind>-<key>-<hash>.o` among `names` (the file names of `dir`), checked against the hash in
// its name. A damaged entry is deleted. A hit makes the entry the newest, so that pruning keeps what builds use.
cache_lookup :: proc(dir: string, names: []string, kind, key: string) -> (object: []byte, ok: bool) {
	prefix := strings.concatenate({kind, "-", key, "-"})
	for name in names {
		if !strings.has_prefix(name, prefix) || !strings.has_suffix(name, ".o") {
			continue
		}
		want := name[len(prefix):len(name) - 2]
		path := strings.concatenate({dir, "/", name})
		data, read_err := os.read_entire_file(path, context.allocator)
		if read_err == nil && len(data) > 0 && len(want) == 64 && rt_sha256_hex(data) == want {
			now := time.now()
			_ = os.change_times(path, now, now)
			return data, true
		}
		_ = os.remove(path)
	}
	return nil, false
}

// Keep the newest RT_CACHE_KEEP runtime entries and the newest TU_CACHE_KEEP module entries; remove temporary files
// that a crashed run left more than a day ago.
cache_prune :: proc(dir: string) {
	infos, err := os.read_directory_by_path(dir, -1, context.allocator)
	if err != nil {
		return
	}
	runtime_entries := make([dynamic]os.File_Info)
	module_entries := make([dynamic]os.File_Info)
	for fi in infos {
		switch {
		case strings.has_prefix(fi.name, "rt-") && strings.has_suffix(fi.name, ".o"):
			append(&runtime_entries, fi)
		case strings.has_prefix(fi.name, "tu-") && strings.has_suffix(fi.name, ".o"):
			append(&module_entries, fi)
		case strings.has_prefix(fi.name, ".tmp-") && time.since(fi.modification_time) > 24 * time.Hour:
			_ = os.remove(strings.concatenate({dir, "/", fi.name}))
		}
	}
	cache_trim(dir, runtime_entries[:], RT_CACHE_KEEP)
	cache_trim(dir, module_entries[:], TU_CACHE_KEEP)
}

// Store the object file `object_path` as the entry of `kind` and `key`. Silent on every failure.
// Safe to call concurrently when `dir` already exists and distinct `salt` values are provided.
cache_store :: proc(dir, kind, key, object_path: string, salt := 0) {
	data, read_err := os.read_entire_file(object_path, context.temp_allocator)
	if read_err != nil || len(data) == 0 {
		return
	}
	name := fmt.tprintf("%s-%s-%s.o", kind, key, rt_sha256_hex(data))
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