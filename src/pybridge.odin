package main

import "core:fmt"
import "core:os"
import "core:strings"

// Opt-in libpython bridge (--pybridge): Python sysconfig auto-discovery, link/compile flags,
// and compile-time star-export inspection for bridged C-extension packages.

Pybridge_Config :: struct {
	python_exe:       string,
	version:          string,
	ver_short:        string,
	prefix:           string,
	base_prefix:      string,
	include_py:       string,
	libdir:           string,
	libpl:            string,
	ldlibrary:        string,
	framework:        string,
	framework_prefix: string,
	sys_paths:        [dynamic]string,
	fingerprint:      string,
}

PYBRIDGE_RT_UNIT :: Rt_Unit {
	name = "rt_pybridge",
	src  = "rt_pybridge.c",
	deps = {"rt_pybridge.c", "rt_pybridge.inc"},
}

pybridge_enabled: bool
pybridge_cfg: Pybridge_Config
pybridge_used: bool
pybridge_star_cache: map[string][]string

// Resolve the target Python interpreter for --pybridge:
//   1. --pybridge-python <path> when given;
//   2. $VIRTUAL_ENV/bin/python3 (Scripts/python.exe on Windows) when VIRTUAL_ENV is set and exists;
//   3. python3 on PATH.
pybridge_resolve_python :: proc(explicit: string) -> string {
	if explicit != "" {
		return explicit
	}
	if venv, has_venv := os.lookup_env("VIRTUAL_ENV", context.allocator); has_venv && venv != "" {
		v := ld_trim_trailing_sep(venv)
		when ODIN_OS == .Windows {
			cand := ld_join(v, "Scripts/python.exe")
		} else {
			cand := ld_join(v, "bin/python3")
		}
		if os.is_file(cand) {
			return cand
		}
	}
	return "python3"
}

// Probe the target Python's sysconfig and sys.path in one subprocess call.
pybridge_init :: proc(opts: Options) {
	pybridge_enabled = opts.pybridge
	pybridge_used = false
	clear(&pybridge_star_cache)
	if !pybridge_enabled {
		return
	}
	py := pybridge_resolve_python(opts.pybridge_python)
	script :: `import sys, sysconfig
print("EXE=" + (sys.executable or ""))
print("VER=" + sys.version.split()[0])
print("VERSHORT=" + f"{sys.version_info.major}.{sys.version_info.minor}")
print("PREFIX=" + (sys.prefix or ""))
print("BASE_PREFIX=" + (sys.base_prefix or ""))
print("INCLUDEPY=" + (sysconfig.get_config_var("INCLUDEPY") or ""))
print("LIBDIR=" + (sysconfig.get_config_var("LIBDIR") or ""))
print("LIBPL=" + (sysconfig.get_config_var("LIBPL") or ""))
print("LDLIBRARY=" + (sysconfig.get_config_var("LDLIBRARY") or ""))
print("PYTHONFRAMEWORK=" + (sysconfig.get_config_var("PYTHONFRAMEWORK") or ""))
print("PYTHONFRAMEWORKPREFIX=" + (sysconfig.get_config_var("PYTHONFRAMEWORKPREFIX") or ""))
for p in sys.path:
    if p:
        print("SYSPATH=" + p)
`
	state, out, err_out, err := os.process_exec(os.Process_Desc{command = {py, "-c", script}}, context.allocator)
	if err != nil || state.exit_code != 0 {
		progress_clear()
		detail := strings.trim_space(string(err_out))
		if detail != "" {
			fmt.eprintfln("canopy: --pybridge failed to probe Python '%s': %s", py, detail)
		} else {
			fmt.eprintfln("canopy: --pybridge failed to run Python '%s' (pass --pybridge-python <path>)", py)
		}
		os.exit(1)
	}
	cfg := Pybridge_Config{}
	cfg.sys_paths = make([dynamic]string)
	for raw in strings.split(string(out), "\n") {
		line := strings.trim_right(raw, "\r")
		if line == "" {
			continue
		}
		eq := strings.index_byte(line, '=')
		if eq < 0 {
			continue
		}
		key := line[:eq]
		val := line[eq + 1:]
		switch key {
		case "EXE":
			cfg.python_exe = val
		case "VER":
			cfg.version = val
		case "VERSHORT":
			cfg.ver_short = val
		case "PREFIX":
			cfg.prefix = val
		case "BASE_PREFIX":
			cfg.base_prefix = val
		case "INCLUDEPY":
			cfg.include_py = val
		case "LIBDIR":
			cfg.libdir = val
		case "LIBPL":
			cfg.libpl = val
		case "LDLIBRARY":
			cfg.ldlibrary = val
		case "PYTHONFRAMEWORK":
			cfg.framework = val
		case "PYTHONFRAMEWORKPREFIX":
			cfg.framework_prefix = val
		case "SYSPATH":
			if val != "" && os.is_dir(val) {
				append(&cfg.sys_paths, val)
			}
		}
	}
	if cfg.python_exe == "" {
		cfg.python_exe = py
	}
	if cfg.include_py == "" || !os.is_file(ld_join(cfg.include_py, "Python.h")) {
		progress_clear()
		fmt.eprintfln("canopy: --pybridge could not find Python.h under '%s' (from '%s')", cfg.include_py, py)
		os.exit(1)
	}
	cfg.fingerprint = fmt.aprintf("%s|%s|%s|%s|%s|%s", cfg.version, cfg.include_py, cfg.libdir, cfg.ldlibrary, cfg.framework_prefix, cfg.python_exe)
	pybridge_cfg = cfg
}

// Compile flags specific to runtime/rt_pybridge.c.
pybridge_compile_flags :: proc() -> []string {
	flags := make([dynamic]string)
	append(&flags, "-DCANOPY_WITH_PYBRIDGE")
	append(&flags, "-I", pybridge_cfg.include_py)
	return flags[:]
}

// Link flags to link libpython with embedded rpath so binaries run without manual DYLD_LIBRARY_PATH / LD_LIBRARY_PATH.
pybridge_link_flags :: proc() -> []string {
	libs := make([dynamic]string)
	cfg := pybridge_cfg
	linked := false

	when ODIN_OS == .Darwin {
		if cfg.framework != "" && cfg.framework_prefix != "" && cfg.ldlibrary != "" {
			fw_bin := ld_join(cfg.framework_prefix, cfg.ldlibrary)
			if os.is_file(fw_bin) {
				append(&libs, fw_bin)
				append_link_flag_dedup_rpath(&libs, strings.concatenate({"-Wl,-rpath,", cfg.framework_prefix}))
				if cfg.libdir != "" {
					append_link_flag_dedup_rpath(&libs, strings.concatenate({"-Wl,-rpath,", cfg.libdir}))
				}
				linked = true
			}
		}
	}
	if !linked && cfg.libdir != "" && cfg.ldlibrary != "" {
		lib_path := ld_join(cfg.libdir, cfg.ldlibrary)
		if os.is_file(lib_path) {
			append(&libs, lib_path)
			append_link_flag_dedup_rpath(&libs, strings.concatenate({"-Wl,-rpath,", cfg.libdir}))
			linked = true
		}
	}
	if !linked && cfg.libpl != "" && cfg.ldlibrary != "" {
		lib_path := ld_join(cfg.libpl, cfg.ldlibrary)
		if os.is_file(lib_path) {
			append(&libs, lib_path)
			append_link_flag_dedup_rpath(&libs, strings.concatenate({"-Wl,-rpath,", cfg.libpl}))
			linked = true
		}
	}
	if !linked {
		if cfg.libdir != "" {
			append(&libs, strings.concatenate({"-L", cfg.libdir}))
			append_link_flag_dedup_rpath(&libs, strings.concatenate({"-Wl,-rpath,", cfg.libdir}))
		}
		if cfg.ver_short != "" {
			append(&libs, strings.concatenate({"-lpython", cfg.ver_short}))
		}
	}
	return libs[:]
}

// Query public export names (`__all__`, else non-underscore `dir(mod)`) of a bridged module for `from pkg import *`.
pybridge_star_exports :: proc(mod_name: string) -> []string {
	if cached, ok := pybridge_star_cache[mod_name]; ok {
		return cached
	}
	script :: `import importlib, sys
m = importlib.import_module(sys.argv[1])
names = getattr(m, "__all__", None)
if names is None:
    names = [k for k in dir(m) if not k.startswith("_")]
for n in names:
    if isinstance(n, str) and n.isidentifier():
        print(n)
`
	py := pybridge_cfg.python_exe if pybridge_cfg.python_exe != "" else "python3"
	state, out, _, err := os.process_exec(os.Process_Desc{command = {py, "-c", script, mod_name}}, context.allocator)
	names := make([dynamic]string)
	if err == nil && state.exit_code == 0 {
		seen := make(map[string]bool)
		for raw in strings.split(string(out), "\n") {
			nm := strings.trim_space(raw)
			if nm != "" && !seen[nm] {
				seen[nm] = true
				append(&names, nm)
			}
		}
	}
	res := names[:]
	pybridge_star_cache[mod_name] = res
	return res
}

// Runtime sys.path list to pass to rt_pybridge_configure(): script dir, --path, PYTHONPATH, and target Python site dirs.
pybridge_runtime_paths :: proc() -> []string {
	out := make([dynamic]string)
	seen := make(map[string]bool)
	add := proc(out: ^[dynamic]string, seen: ^map[string]bool, p: string) {
		if p == "" {
			return
		}
		t := ld_trim_trailing_sep(p)
		if t != "" && !seen[t] && os.is_dir(t) {
			seen[t] = true
			append(out, t)
		}
	}
	if ld_root_dir != "" {
		if abs_root, err := os.get_absolute_path(ld_root_dir, context.allocator); err == nil {
			add(&out, &seen, abs_root)
		} else {
			add(&out, &seen, ld_root_dir)
		}
	}
	for p in ld_cli_paths {
		add(&out, &seen, p)
	}
	for p in ld_env_paths() {
		add(&out, &seen, p)
	}
	for p in pybridge_cfg.sys_paths {
		add(&out, &seen, p)
	}
	return out[:]
}
