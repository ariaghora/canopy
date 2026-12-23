package main

import "core:fmt"
import "core:os"
import "core:slice"
import "core:strings"
import "core:strconv"
import "core:time"
import "core:unicode/utf8"
import "core:crypto/sha2"

// The C step of a build when the program is split into one C file per Python module (src/split.odin):
//   * the runtime object and the object of every module come from the cache (src/cache.odin) when it holds an entry
//     for exactly that C text, else they are compiled, all missing ones in parallel (one C compiler process per core);
//   * the C compiler's output of each job goes to a log file and is written to stderr afterwards, so the jobs never
//     interleave on the terminal and a failed attempt shows nothing;
//   * every module is counted, "compiled" or "reused from the cache", in the progress output.
// A failure of any job makes the caller compile the program as one file, as it did before this step existed.
// $CANOPY_SPLIT_STRICT (set to anything) turns that fallback into the error, for the tests of the splitter.

Cc_Job :: struct {
	module:  int, // index into the units, or -1 for the runtime
	ext_unit: int, // 1..len(EXT_RT_UNITS) for an external runtime TU, 0 otherwise
	label:   string,
	args:    []string, // the arguments after the C compiler's name
	object:  string, // the file the job writes
	key:     string, // cache key of the object, "" when it is not stored
	log:     string, // the file that gets stdout and stderr of the job
	size:    int, // C source byte size for LPT (longest-first) scheduling
	process: os.Process,
	ok:      bool,
}

split_strict :: proc() -> bool {
	_, set := os.lookup_env("CANOPY_SPLIT_STRICT", context.allocator)
	return set
}

// The module as the person knows it: its Python file (a Lib file as Lib/<name>.py).
split_label :: proc(owner: int) -> string {
	if owner == -2 {
		return "string literals"
	}
	if owner >= 0 && owner < len(ld_modules) && ld_modules[owner].path != "" {
		return progress_short(ld_modules[owner].path)
	}
	return fmt.aprintf("module %d", owner)
}

// What the bar of the C step shows (Live mode): modules finished, how many of them came from the cache, the module
// being worked on, and the time since the C step began.
Bar_State :: struct {
	total, done, reused: int,
	runtime, rt_done:    int, // the runtime object: 1 when it has to be compiled (one more unit of the bar), and 1 once it is done
	label:               string,
	start, drawn:        time.Tick,
}

progress_bar: Bar_State

// The C step begins with `total` modules. `runtime` is 1 when the runtime object has to be compiled too: it counts as one
// more unit of the bar, so that the bar is not full while the runtime still compiles.
progress_c_begin :: proc(total: int, runtime: int) {
	now := time.tick_now()
	progress_bar = Bar_State {
		total = total,
		runtime = runtime,
		start = now,
		drawn = now,
	}
}

// Columns of stderr: the terminal's, else $COLUMNS, else 80.
progress_width :: proc() -> int {
	if cols := terminal_columns(); cols > 0 {
		return cols
	}
	if text, set := os.lookup_env("COLUMNS", context.allocator); set {
		if n, parsed := strconv.parse_int(text); parsed && n > 0 {
			return n
		}
	}
	return 80
}

// The last `n` characters of `text`, with "..." in front when it is longer (a path keeps its file name).
progress_tail_chars :: proc(text: string, n: int) -> string {
	count := utf8.rune_count(text)
	if count <= n {
		return text
	}
	dots := "..."
	if n <= 3 {
		return dots[:max(n, 0)]
	}
	skip := count - (n - 3)
	seen := 0
	start := 0
	for _, i in text {
		if seen == skip {
			start = i
			break
		}
		seen += 1
	}
	return strings.concatenate({dots, text[start:]})
}

progress_bar_compose :: proc(b: Bar_State, bar_w: int, counts, tail, label: string) -> string {
	sb := strings.builder_make()
	if bar_w > 0 {
		filled := 0
		if b.total + b.runtime > 0 {
			filled = min(bar_w, bar_w * (b.done + b.rt_done) / (b.total + b.runtime))
		}
		strings.write_string(&sb, "[")
		strings.write_string(&sb, strings.repeat("#", filled))
		strings.write_string(&sb, strings.repeat(".", bar_w - filled))
		strings.write_string(&sb, "] ")
	}
	strings.write_string(&sb, counts)
	strings.write_string(&sb, " ")
	strings.write_string(&sb, label)
	strings.write_string(&sb, tail)
	return strings.to_string(sb)
}

// The bar line for `avail` columns, never longer: the bar shrinks first, then the cache count and the time go, and the
// module name is cut from its left.
progress_bar_text :: proc(avail: int) -> string {
	b := progress_bar
	counts := fmt.tprintf("%d/%d", b.done + b.rt_done, b.total + b.runtime)
	tail := fmt.tprintf("  (%d from cache)  %.1f s", b.reused, time.duration_seconds(time.tick_since(b.start)))
	label_w := utf8.rune_count(b.label)
	sizes := [4]int{20, 10, 5, 0}
	for with_tail in ([2]bool{true, false}) {
		for bar_w in sizes {
			fixed := len(counts) + 1
			if bar_w > 0 {
				fixed += bar_w + 3
			}
			if with_tail {
				fixed += len(tail)
			}
			room := avail - fixed
			if room >= min(label_w, 12) {
				return progress_bar_compose(b, bar_w, counts, tail if with_tail else "", progress_tail_chars(b.label, room))
			}
		}
	}
	return counts[:min(len(counts), max(avail, 0))]
}

progress_c_draw :: proc() {
	progress_bar.drawn = time.tick_now()
	progress_status("%s", progress_bar_text(progress_width() - len("canopy: ") - 1))
}

// A job is starting (live bar only: the plain list has one line per finished module).
progress_c_start :: proc(done, total: int, label: string) {
	if progress_mode == .Live {
		progress_bar.done = done
		progress_bar.total = total
		progress_bar.label = label
		progress_c_draw()
	}
}

// The jobs are running: redraw the bar about every 0.1 s so that its time moves. When every module is done, only the
// runtime can be running.
progress_c_tick :: proc(running_label: string) {
	if progress_mode != .Live || time.duration_seconds(time.tick_since(progress_bar.drawn)) < 0.1 {
		return
	}
	if progress_bar.done >= progress_bar.total {
		progress_bar.label = running_label
	}
	progress_c_draw()
}

// A module is done: `how` says whether it was compiled or reused from the cache; `reused` counts the reused ones so far.
progress_c_module :: proc(done, total: int, label, how: string, reused: int) {
	switch progress_mode {
	case .Off:
	case .Live:
		progress_bar.done = done
		progress_bar.total = total
		progress_bar.reused = reused
		progress_bar.label = label
		progress_c_draw()
	case .Plain:
		progress_status("C module %d of %d: %s (%s)", done, total, label, how)
	}
}

// One runtime translation unit has been compiled (live bar only).
progress_c_runtime_done :: proc() {
	if progress_mode == .Live {
		progress_bar.rt_done += 1
		if progress_bar.rt_done > progress_bar.runtime {
			progress_bar.rt_done = progress_bar.runtime
		}
		progress_c_draw()
	}
}

progress_c_summary :: proc(total, reused, rt_cached, rt_total: int) {
	plural := "" if total == 1 else "s"
	rt_text := ""
	if rt_cached >= rt_total {
		rt_text = "from cache"
	} else if rt_cached == 0 {
		rt_text = "compiled"
	} else {
		rt_text = fmt.tprintf("%d/%d from cache, %d compiled", rt_cached, rt_total, rt_total - rt_cached)
	}
	if progress_mode == .Live {
		progress_keep(
			"C: %d module%s (%d compiled, %d from cache), runtime %s, %.1f s",
			total,
			plural,
			total - reused,
			reused,
			rt_text,
			time.duration_seconds(time.tick_since(progress_bar.start)),
		)
	} else {
		progress_keep("C: %d module%s, %d reused from the cache, %d compiled", total, plural, reused, total - reused)
	}
}

// Start the C compiler on `job`. Returns an error text, or "".
cc_job_start :: proc(opts: Options, job: ^Cc_Job) -> string {
	command := make([]string, len(job.args) + 1)
	command[0] = opts.cc
	copy(command[1:], job.args)
	log, log_err := os.create(job.log)
	if log_err != nil {
		return fmt.aprintf("cannot write %s: %v", job.log, log_err)
	}
	process, start_err := os.process_start(os.Process_Desc{command = command, stdout = log, stderr = log})
	_ = os.close(log)
	if start_err != nil {
		return fmt.aprintf("cannot run C compiler '%s': %v", opts.cc, start_err)
	}
	job.process = process
	return ""
}

// Is the job finished? `timeout == 0` polls non-blocking (WNOHANG); `timeout < 0` waits until exit. Sets job.ok.
cc_job_poll :: proc(job: ^Cc_Job, timeout: time.Duration = 0) -> bool {
	state, wait_err := os.process_wait(job.process, timeout)
	if general, is_general := wait_err.(os.General_Error); is_general && general == .Timeout {
		return false
	}
	job.ok = wait_err == nil && state.exit_code == 0
	return true
}

// What the C compiler wrote for the jobs, on stderr, as it would have been on the terminal.
cc_show_logs :: proc(jobs: []Cc_Job) {
	for job in jobs {
		data, err := os.read_entire_file(job.log, context.allocator)
		if err == nil && len(data) > 0 {
			progress_clear()
			_, _ = os.write(os.stderr, data)
		}
	}
}

// Pack `objects` into a static archive `archive_path` with `ar rcs`, so the linker only pulls in referenced runtime
// translation units. Returns true on success; callers fall back to linking the `.o` list directly if `ar` is absent.
archive_runtime_objects :: proc(archive_path: string, objects: []string) -> bool {
	if len(objects) == 0 {
		return false
	}
	_ = os.remove(archive_path)
	command := make([dynamic]string)
	append(&command, "ar", "rcs", archive_path)
	append(&command, ..objects)
	state, _, _, err := os.process_exec(os.Process_Desc{command = command[:]}, context.allocator)
	return err == nil && state.exit_code == 0 && os.is_file(archive_path)
}

// Append runtime link inputs (static archive when built, else direct object list) to `link_args`.
// On ELF linkers (Linux/BSD), wrap the archive in --start-group/--end-group so inter-subsystem cycles resolve cleanly.
append_runtime_link_inputs :: proc(link_args: ^[dynamic]string, archive_path: string, objects: []string) {
	if archive_runtime_objects(archive_path, objects) {
		when ODIN_OS == .Darwin || ODIN_OS == .Windows {
			append(link_args, archive_path)
		} else {
			append(link_args, "-Wl,--start-group", archive_path, "-Wl,--end-group")
		}
		return
	}
	append(link_args, ..objects)
}

// Append a pre-existing static archive path to `link_args` with platform grouping flags.
append_runtime_archive_arg :: proc(link_args: ^[dynamic]string, archive_path: string) {
	when ODIN_OS == .Darwin || ODIN_OS == .Windows {
		append(link_args, archive_path)
	} else {
		append(link_args, "-Wl,--start-group", archive_path, "-Wl,--end-group")
	}
}

// Whether `rt_dir` has the split per-subsystem runtime translation units (embedded always does).
rt_dir_is_split :: proc(rt_dir: string, embedded: bool) -> bool {
	if embedded {
		return true
	}
	return os.is_file(strings.concatenate({rt_dir, "/rt_base.c"}))
}

Rt_Prep_Result :: struct {
	obj:  string,
	key:  string,
	hit:  bool,
	size: int,
}

Rt_Prep_Ctx :: struct {
	units:       []Rt_Unit,
	opt_mode:    Opt_Mode,
	flags_speed: []string,
	flags_size:  []string,
	rt_dir:      string,
	tmp:         string,
	embedded:    bool,
	use_cache:   bool,
	cache_dir:   string,
	fp:          string,
	index:       ^Cache_Index,
	rt_h:        []byte,
	rt_ih:       []byte,
	has_hdrs:    bool,
	results:     []Rt_Prep_Result,
}

rt_prep_worker :: proc(worker_id: int, start: int, end: int, user_data: rawptr) {
	_ = worker_id
	ctx := (^Rt_Prep_Ctx)(user_data)
	for i in start ..< end {
		u := ctx.units[i]
		flags := ctx.flags_size if rt_unit_for_size(ctx.opt_mode, rt_unit_is_cold(u.name)) else ctx.flags_speed
		obj := fmt.aprintf("%s/%s.o", ctx.tmp, u.name)
		res := Rt_Prep_Result{obj = obj}
		if ctx.use_cache && ctx.has_hdrs {
			if k, k_ok := rt_unit_cache_key_with_headers(ctx.fp, ctx.rt_dir, ctx.embedded, flags, u, ctx.rt_h, ctx.rt_ih); k_ok {
				res.key = k
				if cached_path, hit := cache_lookup_path_indexed(ctx.cache_dir, ctx.index, "rt", k); hit {
					res.obj = cached_path
					res.hit = true
					ctx.results[i] = res
					continue
				}
			}
		}
		if src_bytes, s_ok := rt_file_bytes(u.src, ctx.rt_dir, ctx.embedded); s_ok {
			res.size = len(src_bytes)
		}
		ctx.results[i] = res
	}
}

append_unique_flags :: proc(dst: ^[dynamic]string, src: []string) {
	for flag in src {
		if !slice.contains(dst[:], flag) {
			append(dst, flag)
		}
	}
}

// Append a single linker flag unless an identical `-Wl,-rpath,...` flag is already present.
append_link_flag_dedup_rpath :: proc(dst: ^[dynamic]string, flag: string) {
	if strings.has_prefix(flag, "-Wl,-rpath,") && slice.contains(dst[:], flag) {
		return
	}
	append(dst, flag)
}

// Append standard executable-relative runtime library search paths (rpaths) for relocatable binaries.
append_default_rpaths :: proc(args: ^[dynamic]string) {
	when ODIN_OS == .Darwin {
		rpaths := [?]string {
			"-Wl,-rpath,@executable_path",
			"-Wl,-rpath,@executable_path/lib",
			"-Wl,-rpath,@executable_path/../lib",
			"-Wl,-rpath,@executable_path/../Frameworks",
		}
		for rp in rpaths {
			append_link_flag_dedup_rpath(args, rp)
		}
	} else when ODIN_OS != .Windows {
		append_link_flag_dedup_rpath(args, "-Wl,-rpath,$ORIGIN:$ORIGIN/lib:$ORIGIN/../lib")
	} else {
		_ = args
	}
}

// Append external library link flags while deduplicating `-Wl,-rpath,...` entries against existing link flags.
append_link_ext_libs :: proc(dst: ^[dynamic]string, ext_libs: []string) {
	for flag in ext_libs {
		append_link_flag_dedup_rpath(dst, flag)
	}
}

// The extra TU of an external unit (the CPython C-API shim of the native _cffi_backend), when this build needs it:
// --pybridge supplies the real libpython instead, so the shim (and its duplicate symbols) stays out of that link.
cffi_shim_unit :: proc(ext: Ext_Rt_Unit) -> (u: Rt_Unit, ok: bool) {
	if ext.extra_unit.name == "" || pybridge_enabled {
		return Rt_Unit{}, false
	}
	return ext.extra_unit, true
}

// Extra link libraries of the shim: dlopen lives in libdl on older Linux; libSystem has it on macOS.
cffi_shim_link_libs :: proc(libs: ^[dynamic]string) {
	when ODIN_OS != .Darwin && ODIN_OS != .Windows {
		append_unique_flags(libs, []string{"-ldl"})
	} else {
		_ = libs
	}
}

// Queue cache-miss compile jobs for all split runtime TUs (or fallback single rt.c for an unsplit CANOPY_RUNTIME).
// Returns the ordered list of runtime `.o` paths, how many hit the cache, and total runtime unit count.
queue_runtime_jobs :: proc(
	opts: Options,
	caps: Cc_Caps,
	rt_dir: string,
	tmp: string,
	embedded: bool,
	use_cache: bool,
	cache_dir, fp: string,
	index: ^Cache_Index,
	jobs: ^[dynamic]Cc_Job,
	allow_parallel := true,
) -> (rt_objects: [dynamic]string, rt_keys: [dynamic]string, ext_libs: [dynamic]string, rt_cached: int, rt_total: int) {
	cffi_shim_active = false
	rt_flags_speed := cc_compile_flags(caps, false, true)
	rt_flags_size := cc_compile_flags(caps, true, true)
	active_ext := ext_active_units()
	if !rt_dir_is_split(rt_dir, embedded) {
		obj := strings.concatenate({tmp, "/rt.o"})
		append(&rt_objects, obj)
		args := make([dynamic]string)
		unsplit_flags := rt_flags_size if opts.opt_mode == .Size else rt_flags_speed
		append(&args, ..unsplit_flags)
		for ext in active_ext {
			ef := ext_flags_for_unit(ext)
			append(&args, strings.concatenate({"-D", ext.define}))
			append(&args, ..ef.cflags)
			append_unique_flags(&ext_libs, ef.libs)
		}
		if pybridge_enabled {
			append(&args, ..pybridge_compile_flags())
			append_link_ext_libs(&ext_libs, pybridge_link_flags())
		}
		append(&args, strings.concatenate({rt_dir, "/rt.c"}), "-I", rt_dir, "-o", obj)
		append(jobs, Cc_Job {
			module = -1,
			label  = "the runtime",
			args   = args[:],
			object = obj,
			key    = "",
			log    = strings.concatenate({tmp, "/rt.log"}),
		})
		for ext in active_ext {
			sh, sh_ok := cffi_shim_unit(ext)
			if !sh_ok {
				continue
			}
			cffi_shim_active = true
			cffi_shim_link_libs(&ext_libs)
			sobj := strings.concatenate({tmp, "/", sh.name, ".o"})
			sargs := make([dynamic]string)
			append(&sargs, ..cc_compile_flags(caps, opts.opt_mode == .Size, false))
			append(&sargs, strings.concatenate({"-D", ext.define}), strings.concatenate({rt_dir, "/", sh.src}), "-I", rt_dir, "-o", sobj)
			append(&rt_objects, sobj)
			append(jobs, Cc_Job {
				module = -1,
				label  = sh.src,
				args   = sargs[:],
				object = sobj,
				key    = "",
				log    = strings.concatenate({tmp, "/", sh.name, ".log"}),
			})
		}
		return rt_objects, rt_keys, ext_libs, 0, 1
	}
	active_rt := rt_active_units()
	rt_total = len(active_rt)
	rt_h, h_ok := rt_file_bytes("rt.h", rt_dir, embedded)
	rt_ih, ih_ok := rt_file_bytes("rt_internal.h", rt_dir, embedded)
	results := make([]Rt_Prep_Result, rt_total)
	prep_ctx := Rt_Prep_Ctx {
		units       = active_rt[:],
		opt_mode    = opts.opt_mode,
		flags_speed = rt_flags_speed,
		flags_size  = rt_flags_size,
		rt_dir      = rt_dir,
		tmp         = tmp,
		embedded    = embedded,
		use_cache   = use_cache,
		cache_dir   = cache_dir,
		fp          = fp,
		index       = index,
		rt_h        = rt_h,
		rt_ih       = rt_ih,
		has_hdrs    = h_ok && ih_ok,
		results     = results,
	}
	min_par := 2 if allow_parallel else (rt_total + 1)
	par_for(rt_total, min_par, 2, .Persist, &prep_ctx, rt_prep_worker)

	for u, i in active_rt {
		res := results[i]
		append(&rt_objects, res.obj)
		append(&rt_keys, res.key)
		if res.hit {
			rt_cached += 1
			continue
		}
		u_flags := rt_flags_size if rt_unit_for_size(opts.opt_mode, rt_unit_is_cold(u.name)) else rt_flags_speed
		args := make([dynamic]string)
		append(&args, ..u_flags)
		append(&args, strings.concatenate({rt_dir, "/", u.src}), "-I", rt_dir, "-o", res.obj)
		append(jobs, Cc_Job {
			module = -1,
			label  = u.src,
			args   = args[:],
			object = res.obj,
			key    = res.key,
			log    = fmt.aprintf("%s/%s.log", tmp, u.name),
			size   = res.size,
		})
	}
	cold_rt_flags := rt_flags_size if rt_unit_for_size(opts.opt_mode, true) else rt_flags_speed
	for ext in active_ext {
		u := ext.unit
		_, ext_idx, _ := ext_unit_for_native_mod(ext.native_mod)
		if sh, sh_ok := cffi_shim_unit(ext); sh_ok {
			cffi_shim_active = true
			cffi_shim_link_libs(&ext_libs)
			sflags := make([dynamic]string)
			append(&sflags, ..cc_compile_flags(caps, rt_unit_for_size(opts.opt_mode, true), false))
			append(&sflags, strings.concatenate({"-D", ext.define}))
			sobj := fmt.aprintf("%s/%s.o", tmp, sh.name)
			rt_total += 1
			skey := ""
			shim_hit := false
			if use_cache && h_ok && ih_ok {
				if k, k_ok := rt_unit_cache_key_with_headers(fp, rt_dir, embedded, sflags[:], sh, rt_h, rt_ih); k_ok {
					skey = k
					if cached_obj, hit := cache_lookup_path_indexed(cache_dir, index, "rt", k); hit {
						append(&rt_objects, cached_obj)
						append(&rt_keys, skey)
						rt_cached += 1
						shim_hit = true
					}
				}
			}
			if !shim_hit {
				sargs := make([dynamic]string)
				append(&sargs, ..sflags[:])
				append(&sargs, strings.concatenate({rt_dir, "/", sh.src}), "-I", rt_dir, "-o", sobj)
				append(&rt_objects, sobj)
				append(&rt_keys, skey)
				append(jobs, Cc_Job {
					module = -1,
					label  = sh.src,
					args   = sargs[:],
					object = sobj,
					key    = skey,
					log    = fmt.aprintf("%s/%s.log", tmp, sh.name),
				})
			}
		}
		ef := ext_flags_for_unit(ext)
		append_unique_flags(&ext_libs, ef.libs)
		cc_flags := make([dynamic]string)
		append(&cc_flags, ..cold_rt_flags)
		if ext.define != "" {
			append(&cc_flags, strings.concatenate({"-D", ext.define}))
		}
		if pybridge_enabled && ext.extra_unit.name != "" {
			append(&cc_flags, "-DCANOPY_WITH_PYBRIDGE")
		}
		append(&cc_flags, ..ef.cflags)
		obj := fmt.aprintf("%s/%s.o", tmp, u.name)
		rt_total += 1
		key := ""
		if use_cache && h_ok && ih_ok {
			if k, k_ok := rt_unit_cache_key_with_headers(fp, rt_dir, embedded, cc_flags[:], u, rt_h, rt_ih); k_ok {
				key = k
				if cached_path, hit := cache_lookup_path_indexed(cache_dir, index, "rt", k); hit {
					append(&rt_objects, cached_path)
					append(&rt_keys, key)
					rt_cached += 1
					continue
				}
			}
		}
		append(&rt_objects, obj)
		append(&rt_keys, key)
		size := 0
		if src_bytes, s_ok := rt_file_bytes(u.src, rt_dir, embedded); s_ok {
			size = len(src_bytes)
		}
		args := make([dynamic]string)
		append(&args, ..cc_flags[:])
		append(&args, strings.concatenate({rt_dir, "/", u.src}), "-I", rt_dir, "-o", obj)
		append(jobs, Cc_Job {
			module   = -1,
			ext_unit = ext_idx + 1 if ext_idx >= 0 else 0,
			label    = u.src,
			args     = args[:],
			object   = obj,
			key      = key,
			log      = fmt.aprintf("%s/%s.log", tmp, u.name),
			size     = size,
		})
	}
	if pybridge_enabled {
		u := PYBRIDGE_RT_UNIT
		pflags := pybridge_compile_flags()
		plibs := pybridge_link_flags()
		append_link_ext_libs(&ext_libs, plibs)
		cc_flags := make([dynamic]string)
		append(&cc_flags, ..cold_rt_flags)
		append(&cc_flags, ..pflags)
		obj := fmt.aprintf("%s/%s.o", tmp, u.name)
		rt_total += 1
		key := ""
		if use_cache && h_ok && ih_ok {
			pyb_fp := strings.concatenate({fp, "|pyb|", pybridge_cfg.fingerprint})
			if k, k_ok := rt_unit_cache_key_with_headers(pyb_fp, rt_dir, embedded, cc_flags[:], u, rt_h, rt_ih); k_ok {
				key = k
				if cached_path, hit := cache_lookup_path_indexed(cache_dir, index, "rt", k); hit {
					append(&rt_objects, cached_path)
					append(&rt_keys, key)
					rt_cached += 1
					return rt_objects, rt_keys, ext_libs, rt_cached, rt_total
				}
			}
		}
		append(&rt_objects, obj)
		append(&rt_keys, key)
		size := 0
		if src_bytes, s_ok := rt_file_bytes(u.src, rt_dir, embedded); s_ok {
			size = len(src_bytes)
		}
		args := make([dynamic]string)
		append(&args, ..cc_flags[:])
		append(&args, strings.concatenate({rt_dir, "/", u.src}), "-I", rt_dir, "-o", obj)
		append(jobs, Cc_Job {
			module = -1,
			label  = u.src,
			args   = args[:],
			object = obj,
			key    = key,
			log    = fmt.aprintf("%s/%s.log", tmp, u.name),
			size   = size,
		})
	}
	return rt_objects, rt_keys, ext_libs, rt_cached, rt_total
}

// Run all queued compile jobs across up to `os.get_processor_core_count()` concurrent C compiler processes.
// Jobs are dispatched longest-first (LPT by C source byte size) to minimize tail latency while keeping `jobs[]`
// in deterministic order for log display.
run_cc_jobs :: proc(opts: Options, jobs: []Cc_Job, done_ptr: ^int, total, reused: int) -> (failed: bool, start_error: string) {
	if len(jobs) == 0 {
		return false, ""
	}
	order := make([]int, len(jobs))
	for i in 0 ..< len(jobs) {
		order[i] = i
	}
	if len(order) > 1 {
		// Sort descending by C source size, tie-breaking by original index for determinism.
		// Using insertion sort for small slices or slice.sort_by_with_data via closure-free sort:
		Lpt_Pair :: struct {
			idx:  int,
			size: int,
		}
		pairs := make([]Lpt_Pair, len(jobs))
		for i in 0 ..< len(jobs) {
			pairs[i] = Lpt_Pair{idx = i, size = jobs[i].size}
		}
		slice.sort_by(pairs, proc(a, b: Lpt_Pair) -> bool {
			if a.size != b.size {
				return a.size > b.size
			}
			return a.idx < b.idx
		})
		for p, i in pairs {
			order[i] = p.idx
		}
	}

	limit := max(1, min(os.get_processor_core_count(), len(jobs)))
	next := 0
	running := make([dynamic]int)
	for next < len(order) || len(running) > 0 {
		for !failed && next < len(order) && len(running) < limit {
			ji := order[next]
			if start_msg := cc_job_start(opts, &jobs[ji]); start_msg != "" {
				failed = true
				start_error = start_msg
				break
			}
			progress_c_start(done_ptr^, total, jobs[ji].label)
			append(&running, ji)
			next += 1
		}
		if len(running) == 0 {
			break
		}
		progress_c_tick(jobs[running[0]].label)
		reaped := 0
		k := 0
		for k < len(running) {
			job := &jobs[running[k]]
			if !cc_job_poll(job, 0) {
				k += 1
				continue
			}
			ordered_remove(&running, k)
			reaped += 1
			if !job.ok {
				failed = true
			} else if job.module >= 0 {
				done_ptr^ += 1
				progress_c_module(done_ptr^, total, job.label, "compiled", reused)
			} else if job.module == -1 {
				progress_c_runtime_done()
			}
		}
		if reaped == 0 {
			time.sleep(2 * time.Millisecond)
		}
	}
	return failed, start_error
}

Tu_Prep_Result :: struct {
	object:    string,
	c_path:    string,
	label:     string,
	key:       string,
	size:      int,
	for_size:  bool,
	hidden:    bool,
	hit:       bool,
	write_err: string,
}

Tu_Prep_Ctx :: struct {
	opt_mode:      Opt_Mode,
	units:         []Split_Unit,
	tmp:           string,
	use_cache:     bool,
	has_base_ctx:  bool,
	base_ctx_main: sha2.Context_256,
	base_ctx_hot:  sha2.Context_256,
	base_ctx_size: sha2.Context_256,
	cache_dir:     string,
	index:         ^Cache_Index,
	results:       []Tu_Prep_Result,
}

tu_prep_worker :: proc(worker_id: int, start: int, end: int, user_data: rawptr) {
	_ = worker_id
	ctx := (^Tu_Prep_Ctx)(user_data)
	for i in start ..< end {
		u := ctx.units[i]
		text := unit_text(u)
		object := fmt.aprintf("%s/tu%d.o", ctx.tmp, i)
		for_size := split_unit_for_size(ctx.opt_mode, u)
		hidden := u.owner != 0
		res := Tu_Prep_Result {
			object   = object,
			size     = len(text),
			for_size = for_size,
			hidden   = hidden,
		}
		if ctx.use_cache && ctx.has_base_ctx {
			base_ctx := ctx.base_ctx_main
			if hidden {
				base_ctx = ctx.base_ctx_size if for_size else ctx.base_ctx_hot
			}
			key := tu_cache_key_finish(base_ctx, text)
			res.key = key
			if cached_path, hit := cache_lookup_path_indexed(ctx.cache_dir, ctx.index, "tu", key); hit {
				res.object = cached_path
				res.hit = true
				ctx.results[i] = res
				continue
			}
		}
		c_path := fmt.aprintf("%s/tu%d.c", ctx.tmp, i)
		if err := os.write_entire_file(c_path, text); err != nil {
			res.write_err = fmt.aprintf("cannot write %s: %v", c_path, err)
		} else {
			res.c_path = c_path
		}
		ctx.results[i] = res
	}
}

// Build opts.output from the units: per-subsystem runtime objects (archived as libcanopy_rt.a), one object per
// Python module unit, and the link. `retry` is true when the build failed in a way compiling as one file may avoid.
build_split :: proc(opts: Options, units: []Split_Unit, tmp: string) -> (msg: string, retry: bool) {
	rt_dir, overridden := runtime_override()
	embedded := !overridden
	if embedded {
		rt_dir = tmp
	}
	cache_dir, fp := "", ""
	use_cache := false
	cache_index: Cache_Index
	if dir, dir_ok := rt_cache_dir(); dir_ok {
		if f, f_ok := cc_fingerprint(opts.cc); f_ok {
			cache_dir, fp, use_cache = dir, f, true
			cache_index = cache_index_build(dir)
		}
	}
	strict := split_strict()
	caps := cc_caps(opts.cc)
	jobs := make([dynamic]Cc_Job)
	objects := make([dynamic]string, 0, len(units))

	rt_objects, rt_keys, ext_libs, rt_cached, rt_total := queue_runtime_jobs(opts, caps, rt_dir, tmp, embedded, use_cache, cache_dir, fp, &cache_index, &jobs, len(units) > 1)
	rt_missing := rt_total - rt_cached

	total := len(units)
	progress_c_begin(total, rt_missing)
	done := 0
	reused := 0

	tu_flags_main := cc_compile_flags(caps, opts.opt_mode == .Size, false)
	tu_flags_hot := cc_compile_flags(caps, false, true)
	tu_flags_size := cc_compile_flags(caps, true, true)
	same_hidden_flags := cc_size_opt_flag(caps) == "-O2"

	base_ctx_main, base_ctx_hot, base_ctx_size: sha2.Context_256
	has_base_ctx := false
	if use_cache {
		ok_m, ok_h, ok_s: bool
		base_ctx_main, ok_m = tu_cache_key_init(fp, rt_dir, embedded, tu_flags_main)
		base_ctx_hot, ok_h = tu_cache_key_init(fp, rt_dir, embedded, tu_flags_hot)
		if same_hidden_flags {
			base_ctx_size, ok_s = base_ctx_hot, ok_h
		} else {
			base_ctx_size, ok_s = tu_cache_key_init(fp, rt_dir, embedded, tu_flags_size)
		}
		has_base_ctx = ok_m && ok_h && ok_s
	}
	prep_results := make([]Tu_Prep_Result, total)
	prep_ctx := Tu_Prep_Ctx {
		opt_mode      = opts.opt_mode,
		units         = units,
		tmp           = tmp,
		use_cache     = use_cache,
		has_base_ctx  = has_base_ctx,
		base_ctx_main = base_ctx_main,
		base_ctx_hot  = base_ctx_hot,
		base_ctx_size = base_ctx_size,
		cache_dir     = cache_dir,
		index         = &cache_index,
		results       = prep_results,
	}
	par_for(total, 2, 2, .Persist, &prep_ctx, tu_prep_worker)

	hot_hidden_misses := 0
	size_hidden_misses := 0
	for res in prep_results {
		if !res.hit && res.hidden {
			if res.for_size && !same_hidden_flags {
				size_hidden_misses += 1
			} else {
				hot_hidden_misses += 1
			}
		}
	}
	pch_hot := ""
	pch_size := ""
	if use_cache && (hot_hidden_misses >= 4 || size_hidden_misses >= 4) && caps.is_clang {
		if rt_h, h_ok := rt_file_bytes("rt.h", rt_dir, embedded); h_ok {
			single_threaded := len(units) > 0 && strings.has_prefix(unit_text(units[0]), "#define RT_SINGLE_THREADED")
			if hot_hidden_misses >= 4 {
				if p, p_ok := cache_ensure_rt_pch(opts, cache_dir, fp, tu_flags_hot, rt_h, single_threaded); p_ok {
					pch_hot = p
				}
			}
			if size_hidden_misses >= 4 {
				if p, p_ok := cache_ensure_rt_pch(opts, cache_dir, fp, tu_flags_size, rt_h, single_threaded); p_ok {
					pch_size = p
				}
			}
		}
	}

	for u, i in units {
		res := prep_results[i]
		append(&objects, res.object)
		label := split_label(u.owner)
		if res.hit {
			done += 1
			reused += 1
			progress_c_module(done, total, label, "reused from the cache", reused)
			continue
		}
		if res.write_err != "" {
			return res.write_err, false
		}
		args := make([dynamic]string)
		if !res.hidden {
			append(&args, ..tu_flags_main)
		} else if res.for_size && !same_hidden_flags {
			append(&args, ..tu_flags_size)
			if pch_size != "" {
				append(&args, "-include-pch", pch_size)
			}
		} else {
			append(&args, ..tu_flags_hot)
			if pch_hot != "" {
				append(&args, "-include-pch", pch_hot)
			}
		}
		append(&args, res.c_path, "-I", rt_dir, "-o", res.object)
		append(&jobs, Cc_Job {
			module = i,
			label  = label,
			args   = args[:],
			object = res.object,
			key    = res.key,
			log    = fmt.aprintf("%s/tu%d.log", tmp, i),
			size   = res.size,
		})
	}
	if len(jobs) > 0 && embedded {
		if write_msg := write_embedded_runtime(tmp); write_msg != "" {
			return write_msg, false
		}
	}

	failed, start_error := run_cc_jobs(opts, jobs[:], &done, total, reused)
	if use_cache {
		cache_store_batch(cache_dir, jobs[:])
	}
	if failed {
		active_ext := ext_active_units()
		ext_failed := false
		ext_failed_idx := -1
		for job in jobs {
			if job.ok {
				continue
			}
			if job.ext_unit > 0 && job.ext_unit <= len(EXT_RT_UNITS) {
				idx := job.ext_unit - 1
				ext_invalidate_probe_cache(EXT_RT_UNITS[idx].native_mod)
				if !ext_failed {
					ext_failed = true
					ext_failed_idx = idx
				}
			} else if job.module == -1 && len(active_ext) > 0 {
				if is_ext_err, matched_idx := cc_log_is_ext_lib_error(job.log, active_ext[:], ext_libs[:]); is_ext_err {
					if matched_idx >= 0 {
						ext_invalidate_probe_cache(EXT_RT_UNITS[matched_idx].native_mod)
					} else {
						for ext in active_ext {
							ext_invalidate_probe_cache(ext.native_mod)
						}
					}
					if !ext_failed {
						ext_failed = true
						ext_failed_idx = matched_idx
					}
				}
			}
		}
		if ext_failed && start_error == "" {
			split_job_failed = false
			cc_show_logs(jobs[:])
			return ext_build_fail_msg(ext_failed_idx, active_ext[:], "compile"), false
		}
		split_job_failed = start_error == ""
		if strict {
			if !split_quiet || start_error != "" {
				cc_show_logs(jobs[:])
			}
			return start_error if start_error != "" else "the C compiler failed", false
		}
		return "the C compiler failed", true
	}
	cc_show_logs(jobs[:])
	progress_c_summary(total, reused, rt_cached, rt_total)

	progress_keep("linking %s", opts.output)
	link_args := make([dynamic]string)
	append(&link_args, cc_size_opt_flag(caps) if opts.opt_mode == .Size else "-O2")
	append_link_flags(&link_args, opts, caps)
	append(&link_args, "-o", opts.output)
	append(&link_args, ..objects[:])
	rta_linked := false
	rta_key := ""
	if use_cache && len(rt_keys) > 0 && len(rt_keys) == len(rt_objects) {
		all_keyed := true
		for k in rt_keys {
			if k == "" {
				all_keyed = false
				break
			}
		}
		if all_keyed {
			rta_key = rta_cache_key(fp, rt_keys[:])
			if cached_a, hit := cache_lookup_path_indexed(cache_dir, &cache_index, "rta", rta_key, ".a"); hit {
				append_runtime_archive_arg(&link_args, cached_a)
				rta_linked = true
			}
		}
	}
	if !rta_linked {
		archive_path := strings.concatenate({tmp, "/libcanopy_rt.a"})
		if archive_runtime_objects(archive_path, rt_objects[:]) {
			if use_cache && rta_key != "" {
				cache_store(cache_dir, "rta", rta_key, archive_path, 0, ".a")
			}
			append_runtime_archive_arg(&link_args, archive_path)
		} else {
			append(&link_args, ..rt_objects[:])
		}
	}
	append(&link_args, "-lm")
	when ODIN_OS != .Darwin && ODIN_OS != .Windows {
		append(&link_args, "-lpthread")
	}
	append_link_ext_libs(&link_args, ext_libs[:])
	link := Cc_Job{module = -2, label = "the link", args = link_args[:], log = strings.concatenate({tmp, "/link.log"})}
	if start_msg := cc_job_start(opts, &link); start_msg != "" {
		return start_msg, !strict
	}
	_ = cc_job_poll(&link, -1)
	if !link.ok {
		active_ext := ext_active_units()
		if len(active_ext) > 0 {
			if is_ext_err, matched_idx := cc_log_is_ext_lib_error(link.log, active_ext[:], ext_libs[:]); is_ext_err {
				if matched_idx >= 0 {
					ext_invalidate_probe_cache(EXT_RT_UNITS[matched_idx].native_mod)
				} else {
					for ext in active_ext {
						ext_invalidate_probe_cache(ext.native_mod)
					}
				}
				cc_show_logs({link})
				return ext_build_fail_msg(matched_idx, active_ext[:], "link"), false
			}
		}
		if strict {
			cc_show_logs({link})
			return "the link failed", false
		}
		return "the link failed", true
	}
	cc_show_logs({link})
	strip_executable(opts)
	return "", false
}
