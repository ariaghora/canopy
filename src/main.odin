package main

import "core:fmt"
import vmem "core:mem/virtual"
import "core:os"
import "core:strings"
import "core:unicode/utf8"
import "core:sys/posix"

// Stage 5. Driver: command line, running the stages, calling the C compiler.

Opt_Mode :: enum {
	Tiered, // default: -O2 for user modules & hot core runtime, -Oz/-Os for stdlib/third-party/init TUs
	Size,   // --size: whole-program -Oz (falling back to -Os)
	Speed,  // --O2: whole-program -O2 (overrides tiered defaults)
}

Options :: struct {
	input:       string,
	output:      string,
	emit_c:      string,
	cc:          string,
	dump_tokens: bool,
	dump_ast:    bool,
	w_off:       bool,
	w_error:     bool,
	w_mixed:     bool,
	progress_off:   bool, // --no-progress
	progress_plain: bool, // --progress
	no_split:       bool, // --no-split
	no_strip:       bool, // --no-strip
	opt_mode:       Opt_Mode, // default .Tiered, --size -> .Size, --O2 -> .Speed
	lib_notes:      bool, // --lib-notes
	strip_docstrings: bool, // -OO / --strip-docstrings
	pybridge:       bool, // --pybridge
	pybridge_python: string, // --pybridge-python <path>
	paths:          [dynamic]string, // --path dir (repeatable)
}

// Long expression chains (up to P_MAX_NESTING) make the checker and the emitter recurse once per link, and the 8 MB
// default stack is too small for the longest ones. Raise the soft stack limit to 64 MB (or the hard limit) before
// anything runs; the main thread's stack grows on demand up to it, as in the runtime (rt.c, stack_setup).
raise_stack_limit :: proc() {
	want := posix.rlim_t(64 << 20)
	rl: posix.rlimit
	if posix.getrlimit(.STACK, &rl) != .OK {
		return
	}
	if rl.rlim_cur == posix.RLIM_INFINITY || rl.rlim_cur >= want {
		return
	}
	if rl.rlim_max != posix.RLIM_INFINITY && want > rl.rlim_max {
		want = rl.rlim_max
	}
	if want > rl.rlim_cur {
		rl.rlim_cur = want
		_ = posix.setrlimit(.STACK, &rl)
	}
}

usage :: proc() -> ! {
	fmt.eprintln("usage: canopy file.py [-o out] [--emit-c out.c | --dump-tokens | --dump-ast] [--cc path] [--path dir]... [--size | --O2] [--pybridge] [--pybridge-python path] [-w] [-Werror] [-Wmixed] [--progress | --no-progress] [--no-split] [--no-strip] [--lib-notes] [-OO | --strip-docstrings]")
	fmt.eprintln("  without -o, --emit-c, --dump-tokens or --dump-ast, canopy builds the executable ./file in the")
	fmt.eprintln("  current directory (the source's base name without its extension; file.exe on Windows)")
	fmt.eprintln("  --path dir adds a directory to the module search path after the script directory (repeatable; PYTHONPATH and site-packages are also searched)")
	fmt.eprintln("  by default, user modules and the hot core runtime compile at -O2 while stdlib, third-party and init units")
	fmt.eprintln("  compile for size (-Oz, falling back to -Os); --size compiles everything for size, --O2 compiles everything at -O2")
	fmt.eprintln("  -w turns all warnings off; -Werror makes warnings errors (exit 1, no binary is written);")
	fmt.eprintln("  -Wmixed warns when an untyped variable, field or return holds mixed types (stored as a tagged value)")
	fmt.eprintln("  progress (stderr only): when stderr is a terminal canopy shows the Python files it parses and the C compiler steps on")
	fmt.eprintln("  one self-overwriting line, otherwise it prints nothing extra; --no-progress turns it off, --progress prints it as plain")
	fmt.eprintln("  lines even when stderr is not a terminal (-w does not change it)")
	fmt.eprintln("  a build compiles the C of each Python module as its own file, in parallel, and keeps the objects in a cache folder;")
	fmt.eprintln("  --no-split compiles the whole program as one C file instead (--emit-c always writes the one file)")
	fmt.eprintln("  executables are dead-stripped and have debug/symbol tables stripped by default; --no-strip keeps symbols for debugging")
	fmt.eprintln("  notes about imports inside functions of CPython Lib files that canopy cannot compile (they raise ImportError when run)")
	fmt.eprintln("  are collapsed into one line; --lib-notes prints each of them")
	fmt.eprintln("  --pybridge enables the opt-in libpython bridge for C-extension wheels (.so/.pyd); --pybridge-python path selects the Python")
	fmt.eprintln("  -OO / --strip-docstrings omits docstrings from emitted C and sets __doc__ = None (like python3 -OO)")
	os.exit(2)
}

// The executable built when the command line gives no output mode: the source's base name with its extension
// dropped, in the current directory (`dir/prog.py` gives `prog`, and `prog.exe` on Windows). Returns the name,
// or an error text. It refuses a name that is the source file itself (an input without an extension).
default_output :: proc(input: string) -> (name: string, err: string) {
	base := input
	for i := len(input) - 1; i >= 0; i -= 1 {
		c := input[i]
		when ODIN_OS == .Windows {
			is_sep := c == '/' || c == '\\' || c == ':'
		} else {
			is_sep := c == '/'
		}
		if is_sep {
			base = input[i + 1:]
			break
		}
	}
	stem := base
	for i := len(base) - 1; i >= 0; i -= 1 {
		if base[i] == '.' {
			stem = base[:i]
			break
		}
	}
	if stem == "" {
		return "", fmt.aprintf("cannot derive an output name from '%s'; give one with -o", input)
	}
	when ODIN_OS == .Windows {
		name = strings.concatenate({stem, ".exe"})
	} else {
		name = stem
	}
	in_info, in_err := os.stat(input, context.allocator)
	out_info, out_err := os.stat(name, context.allocator)
	if name == input || (in_err == nil && out_err == nil && os.same_file(in_info, out_info)) {
		return "", fmt.aprintf(
			"the default output name '%s' is the source file itself and would overwrite it; give an output with -o",
			name,
		)
	}
	return name, ""
}

parse_args :: proc() -> Options {
	opts := Options {
		cc = "cc",
	}
	args := os.args[1:]
	for i := 0; i < len(args); i += 1 {
		arg := args[i]
		switch arg {
		case "-o", "--emit-c", "--cc", "--path", "--pybridge-python":
			if i + 1 >= len(args) {
				usage()
			}
			i += 1
			switch arg {
			case "-o":
				opts.output = args[i]
			case "--emit-c":
				opts.emit_c = args[i]
			case "--path":
				append(&opts.paths, args[i])
			case "--pybridge-python":
				opts.pybridge = true
				opts.pybridge_python = args[i]
			case:
				opts.cc = args[i]
			}
		case "--pybridge":
			opts.pybridge = true
		case "--dump-tokens":
			opts.dump_tokens = true
		case "--dump-ast":
			opts.dump_ast = true
		case "-w":
			opts.w_off = true
		case "-Werror":
			opts.w_error = true
		case "-Wmixed":
			opts.w_mixed = true
		case "--no-progress":
			opts.progress_off = true
		case "--progress":
			opts.progress_plain = true
		case "--lib-notes":
			opts.lib_notes = true
		case "--no-split":
			opts.no_split = true
		case "--no-strip":
			opts.no_strip = true
		case "--size":
			opts.opt_mode = .Size
		case "--O2":
			opts.opt_mode = .Speed
		case "-OO", "--strip-docstrings":
			opts.strip_docstrings = true
		case:
			if strings.has_prefix(arg, "-") || opts.input != "" {
				usage()
			}
			opts.input = arg
		}
	}
	if opts.input == "" {
		usage()
	}
	if opts.output == "" && opts.emit_c == "" && !opts.dump_tokens && !opts.dump_ast {
		msg: string
		opts.output, msg = default_output(opts.input)
		if msg != "" {
			fmt.eprintfln("canopy: %s", msg)
			os.exit(2)
		}
	}
	return opts
}

// Reject sources CPython would not read the same way.
check_source_bytes :: proc(data: []byte) {
	if !utf8.valid_string(string(data)) {
		fatal(0, "source file is not valid UTF-8")
	}
	for b, i in data {
		if b == 0 {
			fatal(u32(i), "source code cannot contain null bytes")
		}
	}
	if len(data) >= 0xffff_0000 {
		fatal(0, "source file is too large (limit 4 GB)")
	}
	if len(data) >= 3 && data[0] == 0xef && data[1] == 0xbb && data[2] == 0xbf {
		fatal(0, "a UTF-8 byte order mark is not supported")
	}
}

TOKEN_KIND_NAMES := [Token_Kind]string {
	.Invalid   = "INVALID",
	.Name      = "NAME",
	.Number    = "NUMBER",
	.String    = "STRING",
	.Op        = "OP",
	.Newline   = "NEWLINE",
	.Indent    = "INDENT",
	.Dedent    = "DEDENT",
	.Endmarker = "ENDMARKER",
}

// `<KIND> <line>:<col> <json text>`; line is 1-based, col the 0-based byte column.
// The text is JSON with every non-ASCII character as \uXXXX (like Python's json.dumps).
dump_tokens :: proc() {
	b: strings.Builder
	strings.builder_init(&b)
	defer strings.builder_destroy(&b)

	// Number of lines, as Python's tokenize counts them: a last line without a
	// newline still counts. DEDENT/ENDMARKER at end of input sit at (lines + 1, 0).
	lines := 0
	for c in source {
		if c == '\n' {
			lines += 1
		}
	}
	if len(source) > 0 && source[len(source) - 1] != '\n' {
		lines += 1
	}

	line := 1
	line_start := 0
	scanned := 0
	for i in 0 ..< len(tokens) {
		start := int(tokens.start[i])
		kind := tokens.kind[i]
		for scanned < start {
			if source[scanned] == '\n' {
				line += 1
				line_start = scanned + 1
			}
			scanned += 1
		}
		tok_line, tok_col := line, start - line_start
		if (kind == .Endmarker || kind == .Dedent) && start >= len(source) {
			tok_line, tok_col = lines + 1, 0
		}
		strings.write_string(&b, TOKEN_KIND_NAMES[kind])
		fmt.sbprintf(&b, " %d:%d ", tok_line, tok_col)
		write_json_string(&b, token_text(i))
		strings.write_byte(&b, '\n')
	}
	fmt.print(strings.to_string(b))
}

write_json_string :: proc(b: ^strings.Builder, text: string) {
	strings.write_byte(b, '"')
	for r in text {
		switch r {
		case '"':
			strings.write_string(b, "\\\"")
		case '\\':
			strings.write_string(b, "\\\\")
		case '\n':
			strings.write_string(b, "\\n")
		case '\r':
			strings.write_string(b, "\\r")
		case '\t':
			strings.write_string(b, "\\t")
		case '\b':
			strings.write_string(b, "\\b")
		case '\f':
			strings.write_string(b, "\\f")
		case:
			if r < 0x20 {
				fmt.sbprintf(b, "\\u%04x", u32(r))
			} else if r < 0x80 {
				strings.write_rune(b, r)
			} else if r < 0x10000 {
				fmt.sbprintf(b, "\\u%04x", u32(r))
			} else {
				v := u32(r) - 0x10000
				fmt.sbprintf(b, "\\u%04x\\u%04x", 0xd800 + (v >> 10), 0xdc00 + (v & 0x3ff))
			}
		}
	}
	strings.write_byte(b, '"')
}


// The whole runtime/ folder (rt.c, rt.h, every rt_*.inc, unicode_tables.h, ...) is compiled into the
// canopy executable by `#load_directory`, so the executable works wherever it is copied. The path is
// relative to this file. Every file in the folder is embedded on the next `odin build`, with no source
// edit; a missing folder is a build error. The files are immutable program data (no allocation).
RUNTIME_FILES := #load_directory("../runtime")

// $CANOPY_RUNTIME (a runtime directory on disk, for runtime development) overrides the embedded copy.
// Nothing else is searched: a `runtime/` next to the executable is never used.
runtime_override :: proc() -> (dir: string, ok: bool) {
	dir, ok = os.lookup_env("CANOPY_RUNTIME", context.allocator)
	return dir, ok && dir != ""
}

// Write every embedded runtime file into `dir`. Returns an error text, or "" on success.
write_embedded_runtime :: proc(dir: string) -> string {
	has_rt_c := false
	for f in RUNTIME_FILES {
		if f.name == "rt.c" {
			has_rt_c = true
		}
		path := strings.concatenate({dir, "/", f.name})
		if err := os.write_entire_file(path, f.data); err != nil {
			return fmt.aprintf("cannot write the embedded runtime file %s: %v", path, err)
		}
	}
	if !has_rt_c {
		return "this canopy executable was built without runtime/rt.c"
	}
	return ""
}

// Run the C compiler with `args` after its name. Its output goes to the terminal as before. Returns an error text, or
// "" on success.
run_cc :: proc(opts: Options, args: []string) -> string {
	command := make([]string, len(args) + 1)
	command[0] = opts.cc
	copy(command[1:], args)
	process, start_err := os.process_start(os.Process_Desc{command = command, stdout = os.stdout, stderr = os.stderr})
	if start_err != nil {
		return fmt.aprintf("cannot run C compiler '%s': %v", opts.cc, start_err)
	}
	state, wait_err := os.process_wait(process)
	if wait_err != nil || state.exit_code != 0 {
		return "the C compiler failed"
	}
	return ""
}

// Compile any uncached runtime translation units in parallel and return all runtime object paths.
runtime_objects :: proc(opts: Options, rt_dir, tmp: string, embedded: bool) -> (rt_objects: [dynamic]string, ext_libs: [dynamic]string, msg: string) {
	cache_dir, fp := "", ""
	use_cache := false
	cache_index: Cache_Index
	if dir, dir_ok := rt_cache_dir(); dir_ok {
		if f, f_ok := cc_fingerprint(opts.cc); f_ok {
			cache_dir, fp, use_cache = dir, f, true
			cache_index = cache_index_build(dir)
		}
	}
	caps := cc_caps(opts.cc)
	jobs := make([dynamic]Cc_Job)
	rt_cached, rt_total: int
	rt_objects, _, ext_libs, rt_cached, rt_total = queue_runtime_jobs(opts, caps, rt_dir, tmp, embedded, use_cache, cache_dir, fp, &cache_index, &jobs)
	if len(jobs) == 0 {
		progress_keep("reusing the cached runtime")
		return rt_objects, ext_libs, ""
	}
	if rt_cached == 0 {
		progress_keep("compiling the runtime (%d units; cached for the next builds)", len(jobs))
	} else {
		progress_keep("compiling %d of %d runtime units (%d from cache)", len(jobs), rt_total, rt_cached)
	}
	done := 0
	progress_c_begin(0, len(jobs))
	failed, start_error := run_cc_jobs(opts, jobs[:], &done, 0, 0)
	cc_show_logs(jobs[:])
	if use_cache {
		cache_store_batch(cache_dir, jobs[:], "rt")
	}
	if failed {
		for job in jobs {
			if !job.ok && job.ext_unit > 0 && job.ext_unit <= len(EXT_RT_UNITS) {
				ext_invalidate_probe_cache(EXT_RT_UNITS[job.ext_unit - 1].native_mod)
			}
		}
		return nil, nil, start_error if start_error != "" else "the C compiler failed"
	}
	return rt_objects, ext_libs, ""
}

run_c_compiler :: proc(opts: Options, c_text: string, tmp: string) -> string {
	if !opts.no_split {
		if units, ok := split_program(c_text); ok {
			msg, retry := build_split_retry(opts, units, tmp)
			if msg == "" || !retry {
				return msg
			}
			progress_keep("compiling the modules one by one failed; compiling the program as one C file")
		} else if split_strict() {
			return "the C text cannot be split into modules"
		} else {
			progress_keep("the C text cannot be split into modules; compiling it as one C file")
		}
	}
	c_path := strings.concatenate({tmp, "/program.c"})
	if err := os.write_entire_file(c_path, c_text); err != nil {
		return fmt.aprintf("cannot write %s: %v", c_path, err)
	}
	rt_dir, overridden := runtime_override()
	embedded := !overridden
	if embedded {
		if msg := write_embedded_runtime(tmp); msg != "" {
			return msg
		}
		rt_dir = tmp
	}
	rt_objs, ext_libs, rt_msg := runtime_objects(opts, rt_dir, tmp, embedded)
	if rt_msg != "" {
		return rt_msg
	}
	caps := cc_caps(opts.cc)
	program_object := strings.concatenate({tmp, "/program.o"})
	progress_keep("compiling the program's C")
	prog_args := make([dynamic]string)
	prog_flags := cc_compile_flags(caps, opts.opt_mode == .Size, false)
	append(&prog_args, ..prog_flags)
	append(&prog_args, c_path, "-I", rt_dir, "-o", program_object)
	if msg := run_cc(opts, prog_args[:]); msg != "" {
		return msg
	}
	progress_keep("linking %s", opts.output)
	link_args := make([dynamic]string)
	append(&link_args, cc_size_opt_flag(caps) if opts.opt_mode == .Size else "-O2")
	append_link_flags(&link_args, opts, caps)
	append(&link_args, "-o", opts.output, program_object)
	append_runtime_link_inputs(&link_args, strings.concatenate({tmp, "/libcanopy_rt.a"}), rt_objs[:])
	append(&link_args, "-lm")
	when ODIN_OS != .Darwin && ODIN_OS != .Windows {
		append(&link_args, "-lpthread")
	}
	append_link_ext_libs(&link_args, ext_libs[:])
	if msg := run_cc(opts, link_args[:]); msg != "" {
		return msg
	}
	strip_executable(opts)
	return ""
}

// Append platform dead-stripping and symbol-stripping flags to a link command.
append_link_flags :: proc(args: ^[dynamic]string, opts: Options, caps: Cc_Caps) {
	when ODIN_OS == .Darwin {
		_ = caps
		append(args, "-Wl,-dead_strip")
		append(args, "-Wl,-exported_symbol,_main")
		if cffi_shim_active {
			for name in CFFI_SHIM_EXPORTS {
				append(args, fmt.aprintf("-Wl,-exported_symbol,_%s", name))
			}
		}
		if !opts.no_strip {
			append(args, "-Wl,-S", "-Wl,-x")
		}
	} else when ODIN_OS != .Windows {
		append(args, "-Wl,--gc-sections")
		if cffi_shim_active {
			for name in CFFI_SHIM_EXPORTS {
				append(args, fmt.aprintf("-Wl,--export-dynamic-symbol=%s", name))
			}
		}
		if caps.has_icf_safe {
			append(args, "-Wl,--icf=safe")
		}
		if !opts.no_strip {
			append(args, "-Wl,-s")
		}
	} else {
		_ = caps
	}
	append_default_rpaths(args)
}

// On macOS, ld64 -S/-x removes debug and local symbols but retains non-exported global symbols in the symtab;
// running `strip` removes them too (and preserves arm64 ad-hoc code signing). Best-effort if `strip` is absent.
strip_executable :: proc(opts: Options) {
	if opts.no_strip {
		return
	}
	when ODIN_OS == .Darwin {
		// A full `strip` also removes the exported global symbols; a binary that exports the C-API shim to dlopen'ed CFFI modules keeps them.
		strip_cmd := []string{"strip", "-x", opts.output} if cffi_shim_active else []string{"strip", opts.output}
		_, _, _, _ = os.process_exec(os.Process_Desc{command = strip_cmd}, context.allocator)
	}
}

build_executable :: proc(opts: Options, c_text: string) {
	tmp, tmp_err := os.make_directory_temp("", "canopy-*", context.allocator)
	if tmp_err != nil {
		progress_clear()
		fmt.eprintfln("canopy: cannot create a temporary directory: %v", tmp_err)
		os.exit(1)
	}
	msg := run_c_compiler(opts, c_text, tmp)
	os.remove_all(tmp) // on success and on every failure; os.exit would skip a defer
	if msg != "" {
		progress_clear()
		fmt.eprintfln("canopy: %s", msg)
		os.exit(1)
	}
}

main :: proc() {
	raise_stack_limit()
	arenas_init()
	context.allocator = vmem.arena_allocator(&whole_arena)
	opts := parse_args()
	ld_lib_notes_full = opts.lib_notes
	strip_docstrings = opts.strip_docstrings
	progress_init(opts.progress_off || opts.dump_tokens || opts.dump_ast, opts.progress_plain)

	source_path = opts.input
	data, read_err := os.read_entire_file(opts.input, context.allocator)
	if read_err != nil {
		fmt.eprintfln("canopy: cannot read %s: %v", opts.input, read_err)
		os.exit(1)
	}
	check_source_bytes(data)
	source = data
	globals_init()
	progress_file(opts.input)

	tokens = lex(source)
	if opts.dump_tokens {
		dump_tokens()
		return
	}

	parse()
	ast_verify_stable()
	if opts.dump_ast {
		dump_ast()
		return
	}
	pybridge_init(opts)
	ext_probe_init(opts.cc)
	_ = load_user_modules_and_flatten(opts.input, opts.paths[:])
	progress_parsed()
	lib_notes_report()
	ext_missing_notes_report()

	w_warn_options = Warn_Options{off = opts.w_off, error = opts.w_error, mixed = opts.w_mixed}
	progress_stage_begin("checking")
	check()
	if warnings_run() > 0 && opts.w_error {
		progress_clear()
		os.exit(1)
	}

	progress_stage_begin("emitting C")
	c_text := emit_c()
	if opts.emit_c != "" {
		if err := os.write_entire_file(opts.emit_c, c_text); err != nil {
			progress_clear()
			fmt.eprintfln("canopy: cannot write %s: %v", opts.emit_c, err)
			os.exit(1)
		}
	}
	if opts.output != "" {
		build_executable(opts, c_text)
		progress_done(fmt.tprintf("built %s", opts.output))
	} else if opts.emit_c != "" {
		progress_done(fmt.tprintf("wrote %s", opts.emit_c))
	}
	par_pool_shutdown()
	vmem.arena_destroy(&c_arena)
}
