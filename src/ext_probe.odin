package main

import "core:crypto/sha2"
import "core:fmt"
import "core:os"
import "core:strings"
import "core:time"

// Lazy, cached host C-library availability probing for on-demand external native cores (EXT_RT_UNITS).
//
// Probing is strictly on demand: programs that never import an external-library module pay zero probes
// and zero extra process spawns. On the first import targeting an EXT_RT_UNITS entry, Canopy resolves
// its pkg-config / Homebrew / fallback flags and compiles+links a minimal ISO C11 probe with the active
// `--cc` compiler so both header lookup and library linkage are verified in one shot.
//
// Positive probe results are memoized both in memory (within a compiler invocation) and on disk in
// Canopy's cache directory as `ext-<key>.probe`, keyed by compiler fingerprint, resolved flags, unit
// probe source, and relevant environment variables (such as PKG_CONFIG_PATH and LIBRARY_PATH). Negative
// results are memoized only in memory so installing a missing C library takes effect immediately.

EXT_PROBE_FORMAT :: "ext-probe-1"

// Environment variables beyond RT_CC_ENV that steer pkg-config or linker library discovery.
EXT_PROBE_ENV := [?]string {
	"PKG_CONFIG_PATH",
	"PKG_CONFIG_LIBDIR",
	"PKG_CONFIG_SYSROOT_DIR",
	"LIBRARY_PATH",
	"LD_LIBRARY_PATH",
	"DYLD_LIBRARY_PATH",
	"DYLD_FALLBACK_LIBRARY_PATH",
	"CFLAGS",
	"CPPFLAGS",
	"LDFLAGS",
}

Ext_Probe_Result :: struct {
	probed:     bool,
	available:  bool,
	flags:      Ext_Lib_Flags,
	detail:     string,
	cache_path: string,
}

Ext_Missing_Note :: struct {
	native_mod: string,
	pkg_name:   string,
	header:     string,
	libs:       string,
}

ext_probe_cc: string
ext_probe_mem: map[string]Ext_Probe_Result
ext_missing_notes: [dynamic]Ext_Missing_Note

// Initialize per-invocation probe state with the active C compiler (does not spawn any process).
ext_probe_init :: proc(cc: string) {
	ext_probe_cc = cc if cc != "" else "cc"
	clear(&ext_probe_mem)
	clear(&ext_missing_notes)
}

// Look up the EXT_RT_UNITS entry for native module `name` generically across the whole table.
ext_unit_for_native_mod :: proc(name: string) -> (unit: Ext_Rt_Unit, idx: int, ok: bool) {
	for ext, i in EXT_RT_UNITS {
		if ext.native_mod == name {
			return ext, i, true
		}
	}
	return Ext_Rt_Unit{}, -1, false
}

// Minimal ISO C11 probe source for `ext`, with a safe fallback for any EXT_RT_UNITS entry without custom probe_c.
ext_probe_source :: proc(ext: Ext_Rt_Unit) -> string {
	if ext.probe_c != "" {
		return ext.probe_c
	}
	if ext.header != "" {
		return fmt.aprintf("#include <%s>\nint main(void) { return 0; }\n", ext.header)
	}
	return "int main(void) { return 0; }\n"
}

// Compute the disk-cache key for one external-library probe.
ext_probe_cache_key :: proc(cc: string, ext: Ext_Rt_Unit, ef: Ext_Lib_Flags, probe_src: string) -> (key: string, ok: bool) {
	fp, fp_ok := cc_fingerprint(cc)
	if !fp_ok {
		return "", false
	}
	ctx: sha2.Context_256
	sha2.init_256(&ctx)
	rt_hash_field(&ctx, RT_CACHE_FORMAT)
	rt_hash_field(&ctx, EXT_PROBE_FORMAT)
	rt_hash_field(&ctx, fp)
	rt_hash_field(&ctx, ext.native_mod)
	rt_hash_field(&ctx, ext.pkg_name)
	rt_hash_field(&ctx, ext.define)
	rt_hash_field(&ctx, ext.homebrew_pkg)
	rt_hash_field(&ctx, ext.header)
	rt_hash_field(&ctx, probe_src)
	rt_hash_field(&ctx, "cflags")
	for f in ef.cflags {
		rt_hash_field(&ctx, f)
	}
	rt_hash_field(&ctx, "libs")
	for f in ef.libs {
		rt_hash_field(&ctx, f)
	}
	for name in EXT_PROBE_ENV {
		val, set := os.lookup_env(name, context.allocator)
		rt_hash_field(&ctx, fmt.tprintf("%s=%s (%v)", name, val, set))
	}
	digest: [32]byte
	sha2.final(&ctx, digest[:])
	return rt_hex(digest[:16]), true
}

ext_probe_disk_lookup :: proc(cache_dir, key: string) -> (path: string, hit: bool) {
	p := fmt.aprintf("%s/ext-%s.probe", cache_dir, key)
	data, err := os.read_entire_file(p, context.temp_allocator)
	if err != nil {
		return "", false
	}
	if string(data) == "ok\n" {
		now := time.now()
		_ = os.change_times(p, now, now)
		return p, true
	}
	_ = os.remove(p)
	return "", false
}

ext_probe_disk_store :: proc(cache_dir, key: string) -> string {
	final := fmt.aprintf("%s/ext-%s.probe", cache_dir, key)
	if os.exists(final) {
		return final
	}
	if !os.is_dir(cache_dir) {
		if os.make_directory_all(cache_dir, os.Permissions{.Read_User, .Write_User, .Execute_User}) != nil && !os.is_dir(cache_dir) {
			return ""
		}
	}
	temp := fmt.tprintf("%s/.tmp-ext-%s-%d", cache_dir, key, os.get_pid())
	if os.write_entire_file(temp, "ok\n") != nil {
		_ = os.remove(temp)
		return ""
	}
	if os.rename(temp, final) != nil {
		_ = os.remove(temp)
		return ""
	}
	return final
}

// Pick one concise, informative diagnostic line from C compiler/linker probe output.
ext_extract_cc_detail :: proc(err_text, out_text: string) -> string {
	src := err_text if strings.trim_space(err_text) != "" else out_text
	if src == "" {
		return ""
	}
	first_nonempty := ""
	for raw in strings.split(src, "\n", context.temp_allocator) {
		line := strings.trim_space(raw)
		if line == "" {
			continue
		}
		if first_nonempty == "" {
			first_nonempty = line
		}
		if strings.contains(line, "fatal error:") ||
		   strings.contains(line, "error:") ||
		   strings.contains(line, "cannot find") ||
		   strings.contains(line, "not found") ||
		   strings.contains(line, "unable to find") ||
		   strings.contains(line, "No such file") ||
		   strings.contains(line, "undefined") {
			if len(line) > 240 {
				return strings.clone(line[:240])
			}
			return strings.clone(line)
		}
	}
	if len(first_nonempty) > 240 {
		return strings.clone(first_nonempty[:240])
	}
	return strings.clone(first_nonempty)
}

// Run one tiny compile+link probe with `cc` to verify both header lookup and library linkage.
ext_run_cc_probe :: proc(cc: string, ef: Ext_Lib_Flags, probe_src: string) -> (ok: bool, detail: string) {
	tmp, tmp_err := os.make_directory_temp("", "canopy-probe-*", context.allocator)
	if tmp_err != nil {
		return false, fmt.aprintf("cannot create temporary probe directory: %v", tmp_err)
	}
	defer _ = os.remove_all(tmp)
	src_path := strings.concatenate({tmp, "/probe.c"})
	if w_err := os.write_entire_file(src_path, probe_src); w_err != nil {
		return false, fmt.aprintf("cannot write probe source: %v", w_err)
	}
	when ODIN_OS == .Windows {
		out_path := strings.concatenate({tmp, "/probe.exe"})
	} else {
		out_path := strings.concatenate({tmp, "/probe"})
	}
	cmd := make([dynamic]string, 0, 8 + len(ef.cflags) + len(ef.libs))
	append(&cmd, cc, "-std=c11")
	append(&cmd, ..ef.cflags)
	append(&cmd, src_path, "-o", out_path)
	append(&cmd, ..ef.libs)
	state, out, err_out, exec_err := os.process_exec(os.Process_Desc{command = cmd[:]}, context.allocator)
	if exec_err != nil {
		return false, fmt.aprintf("cannot run C compiler '%s': %v", cc, exec_err)
	}
	if state.exit_code == 0 {
		return true, ""
	}
	return false, ext_extract_cc_detail(string(err_out), string(out))
}

// Lazily probe host availability for `ext` (headers + link in one shot), using memory + disk cache.
ext_probe_unit :: proc(ext: Ext_Rt_Unit) -> Ext_Probe_Result {
	if cached, found := ext_probe_mem[ext.native_mod]; found && cached.probed {
		return cached
	}
	cc := ext_probe_cc if ext_probe_cc != "" else "cc"
	ef := ext_resolve_pkg_flags(ext.pkg_name, ext.fallback_libs, ext.homebrew_pkg)
	probe_src := ext_probe_source(ext)

	cache_dir, has_dir := rt_cache_dir()
	key, has_key := "", false
	if has_dir {
		key, has_key = ext_probe_cache_key(cc, ext, ef, probe_src)
		if has_key {
			if hit_path, hit := ext_probe_disk_lookup(cache_dir, key); hit {
				res := Ext_Probe_Result {
					probed     = true,
					available  = true,
					flags      = ef,
					cache_path = hit_path,
				}
				ext_probe_mem[ext.native_mod] = res
				return res
			}
		}
	}

	ok, detail := ext_run_cc_probe(cc, ef, probe_src)
	cache_path := ""
	if ok && has_dir && has_key {
		cache_path = ext_probe_disk_store(cache_dir, key)
	}
	res := Ext_Probe_Result {
		probed     = true,
		available  = ok,
		flags      = ef,
		detail     = detail,
		cache_path = cache_path,
	}
	ext_probe_mem[ext.native_mod] = res
	return res
}

// Convenience helper returning whether `ext` is available on the build host.
ext_probe_available :: proc(ext: Ext_Rt_Unit) -> bool {
	return ext_probe_unit(ext).available
}

// Return resolved flags for `ext`, reusing the flags already resolved during probing when available.
ext_flags_for_unit :: proc(ext: Ext_Rt_Unit) -> Ext_Lib_Flags {
	if cached, found := ext_probe_mem[ext.native_mod]; found && cached.probed {
		return cached.flags
	}
	return ext_resolve_pkg_flags(ext.pkg_name, ext.fallback_libs, ext.homebrew_pkg)
}

// Remove any stale on-disk and in-memory probe cache entry for `native_mod` (called if a C build step fails).
ext_invalidate_probe_cache :: proc(native_mod: string) {
	if cached, found := ext_probe_mem[native_mod]; found {
		if cached.cache_path != "" {
			_ = os.remove(cached.cache_path)
		}
		delete_key(&ext_probe_mem, native_mod)
		return
	}
	if ext, _, ok := ext_unit_for_native_mod(native_mod); ok {
		if cache_dir, has_dir := rt_cache_dir(); has_dir {
			cc := ext_probe_cc if ext_probe_cc != "" else "cc"
			ef := ext_resolve_pkg_flags(ext.pkg_name, ext.fallback_libs, ext.homebrew_pkg)
			if key, has_key := ext_probe_cache_key(cc, ext, ef, ext_probe_source(ext)); has_key {
				_ = os.remove(fmt.tprintf("%s/ext-%s.probe", cache_dir, key))
			}
		}
	}
}

ext_libs_display :: proc(ext: Ext_Rt_Unit, ef: Ext_Lib_Flags) -> string {
	if len(ef.libs) > 0 {
		return strings.join(ef.libs, " ")
	}
	if len(ext.fallback_libs) > 0 {
		return strings.join(ext.fallback_libs, " ")
	}
	return ext.pkg_name
}

// Clear, actionable compile error for an unguarded import of a missing host C library.
ext_missing_fatal_msg :: proc(mod_name: string, ext: Ext_Rt_Unit, res: Ext_Probe_Result) -> string {
	cc := ext_probe_cc if ext_probe_cc != "" else "cc"
	libs_str := ext_libs_display(ext, res.flags)
	hdr_part := fmt.tprintf("header <%s>, ", ext.header) if ext.header != "" else ""
	detail_part := fmt.tprintf(" (%s)", res.detail) if res.detail != "" else ""
	install_hint := fmt.tprintf("install the '%s' development package (e.g. Homebrew '%s') or set PKG_CONFIG_PATH", ext.pkg_name, ext.homebrew_pkg) if ext.homebrew_pkg != "" else fmt.tprintf("install the '%s' development package or set PKG_CONFIG_PATH", ext.pkg_name)
	return fmt.aprintf(
		"import of '%s' requires C library '%s' (%spkg-config '%s', link flags '%s'), which could not be compiled or linked with '%s'%s; %s",
		mod_name,
		ext.pkg_name,
		hdr_part,
		ext.pkg_name,
		libs_str,
		cc,
		detail_part,
		install_hint,
	)
}

// Concise runtime ImportError message for a function-local Lib fallback when a host C library is missing.
ext_missing_short_msg :: proc(ext: Ext_Rt_Unit, res: Ext_Probe_Result) -> string {
	libs_str := ext_libs_display(ext, res.flags)
	if ext.header != "" {
		return fmt.aprintf("native core '%s' unavailable: missing C library '%s' (<%s>, %s)", ext.native_mod, ext.pkg_name, ext.header, libs_str)
	}
	return fmt.aprintf("native core '%s' unavailable: missing C library '%s' (%s)", ext.native_mod, ext.pkg_name, libs_str)
}

// Record a visible `canopy: note:` (deduplicated per native core) when guarded fallback skips a missing C library.
ext_missing_note :: proc(ext: Ext_Rt_Unit, res: Ext_Probe_Result) {
	for n in ext_missing_notes {
		if n.native_mod == ext.native_mod {
			return
		}
	}
	append(&ext_missing_notes, Ext_Missing_Note {
		native_mod = ext.native_mod,
		pkg_name   = ext.pkg_name,
		header     = ext.header,
		libs       = ext_libs_display(ext, res.flags),
	})
}

// Emit collected missing-C-library notes to stderr once, right after module loading.
ext_missing_notes_report :: proc() {
	if len(ext_missing_notes) == 0 {
		return
	}
	progress_clear()
	for n in ext_missing_notes {
		if n.header != "" {
			fmt.eprintf(
				"canopy: note: native core '%s' unavailable on this host (missing C library '%s' / <%s>; tried '%s'); using except ImportError fallback\n",
				n.native_mod,
				n.pkg_name,
				n.header,
				n.libs,
			)
		} else {
			fmt.eprintf(
				"canopy: note: native core '%s' unavailable on this host (missing C library '%s'; tried '%s'); using except ImportError fallback\n",
				n.native_mod,
				n.pkg_name,
				n.libs,
			)
		}
	}
}

// Check whether a compiler/linker log failed due to a missing external library or header.
// Returns matched=true and the matching EXT_RT_UNITS index (or -1 if a generic -l link failure matched).
cc_log_is_ext_lib_error :: proc(log_path: string, active_ext: []Ext_Rt_Unit, ext_libs: []string) -> (matched: bool, ext_idx: int) {
	if len(active_ext) == 0 || log_path == "" {
		return false, -1
	}
	data, err := os.read_entire_file(log_path, context.temp_allocator)
	if err != nil || len(data) == 0 {
		return false, -1
	}
	log := string(data)
	has_hdr_missing := strings.contains(log, "file not found") || strings.contains(log, "No such file or directory")
	for ext in active_ext {
		_, idx, ok := ext_unit_for_native_mod(ext.native_mod)
		if !ok {
			continue
		}
		if has_hdr_missing && ext.header != "" && strings.contains(log, ext.header) {
			return true, idx
		}
		ef := ext_flags_for_unit(ext)
		if cc_log_matches_libs(log, ef.libs) || cc_log_matches_libs(log, ext.fallback_libs) {
			return true, idx
		}
	}
	if cc_log_matches_libs(log, ext_libs) {
		return true, -1
	}
	if strings.contains(log, "cannot find -l") ||
	   strings.contains(log, "library not found for -l") ||
	   strings.contains(log, "unable to find library -l") {
		return true, -1
	}
	return false, -1
}

cc_log_matches_libs :: proc(log: string, libs: []string) -> bool {
	for flag in libs {
		if !strings.has_prefix(flag, "-l") || len(flag) <= 2 {
			continue
		}
		lib := flag[2:]
		if strings.contains(log, fmt.tprintf("cannot find -l%s", lib)) ||
		   strings.contains(log, fmt.tprintf("unable to find library -l%s", lib)) ||
		   strings.contains(log, fmt.tprintf("library not found for -l%s", lib)) ||
		   strings.contains(log, fmt.tprintf("library '%s' not found", lib)) ||
		   strings.contains(log, fmt.tprintf("cannot open -l%s", lib)) {
			return true
		}
	}
	return false
}

// Clear, non-retryable build error message when a C compile or link step still fails on an external library.
ext_build_fail_msg :: proc(ext_idx: int, active_ext: []Ext_Rt_Unit, phase: string) -> string {
	if ext_idx >= 0 && ext_idx < len(EXT_RT_UNITS) {
		ext := EXT_RT_UNITS[ext_idx]
		ef := ext_flags_for_unit(ext)
		libs_str := ext_libs_display(ext, ef)
		hdr_part := fmt.tprintf(" (<%s>, %s)", ext.header, libs_str) if ext.header != "" else fmt.tprintf(" (%s)", libs_str)
		install_hint := fmt.tprintf("install the '%s' development package (e.g. Homebrew '%s') or set PKG_CONFIG_PATH", ext.pkg_name, ext.homebrew_pkg) if ext.homebrew_pkg != "" else fmt.tprintf("install the '%s' development package or set PKG_CONFIG_PATH", ext.pkg_name)
		return fmt.aprintf(
			"external C library '%s'%s failed to %s for native core '%s'; %s",
			ext.pkg_name,
			hdr_part,
			phase,
			ext.native_mod,
			install_hint,
		)
	}
	names := make([dynamic]string, 0, len(active_ext), context.temp_allocator)
	for ext in active_ext {
		append(&names, ext.pkg_name)
	}
	return fmt.aprintf(
		"external C library (%s) failed to %s; install the required development package or set PKG_CONFIG_PATH",
		strings.join(names[:], ", ", context.temp_allocator),
		phase,
	)
}
