package main

import "core:c/libc"
import "core:mem"
import vmem "core:mem/virtual"
import "core:os"
import "core:slice"
import "core:strings"

// Parallel multi-file frontend: wave/frontier discovery + concurrent file read, UTF-8 check,
// lexing, parsing, and closure conversion on per-worker private arenas, followed by deterministic
// main-thread merging into the canonical global AST/extra/intern tables.
//
// Workers never call `fatal()`/`os.exit(1)` directly; any read/UTF-8/lex/parse error is captured
// via thread-local `Fe_Err_Catch` (`setjmp`/`longjmp`) onto the per-file `Par_Parsed_File` record
// and replayed by the main thread in strict deterministic discovery order if that module is loaded.

Fe_Err_Catch :: struct {
	active:  bool,
	pos:     u32,
	message: string,
	jmp:     libc.jmp_buf,
}

@(thread_local)
fe_err_catch: ^Fe_Err_Catch

Fe_Str_Entry :: struct {
	key: u32,
	val: string,
}

Par_Parsed_File :: struct {
	path:          string,
	data:          []byte, // allocated from persist allocator so rec.data stays valid
	root:          u32,
	local_nodes:   []Node,
	local_extra:   []u32,
	local_strings: []string,

	cdef_target:   [][2]u32,
	deco_base:     []Fe_Str_Entry,
	deco_owner:    []Fe_Str_Entry,
	rtc_targets:   []u32,
	cb_body_names: []u32,
	gen_nested:    []u32,
	have_walrus:   bool,
	p_rtc_made:    bool,

	has_err:       bool,
	err_is_read:   bool,
	err_pos:       u32,
	err_msg:       string,
}

// Snapshot of the main thread's read-only frontend tables, copied into each worker's
// `@(thread_local)` bindings before parallel non-parsing stages (checking, pruning, emission, split).
Par_Ro_Snapshot :: struct {
	source:             []byte,
	source_path:        string,
	source_units:       [dynamic]Source_Unit,
	source_is_combined: bool,
	nodes:              [dynamic]Node,
	extra:              [dynamic]u32,
	intern_names:       [dynamic]string,
	cdef_target:        map[u32]u32,
	deco_base:          map[u32]string,
	deco_owner:         map[u32]string,
	rtc_targets:        map[u32]bool,
	cb_body_names:      map[u32]bool,
	gen_nested:         map[u32]bool,
	have_walrus:        bool,
	p_rtc_made:         bool,
}

par_capture_ro_snap :: proc() -> Par_Ro_Snapshot {
	return Par_Ro_Snapshot {
		source             = source,
		source_path        = source_path,
		source_units       = source_units,
		source_is_combined = source_is_combined,
		nodes              = nodes,
		extra              = extra,
		intern_names       = intern_names,
		cdef_target        = cdef_target,
		deco_base          = deco_base,
		deco_owner         = deco_owner,
		rtc_targets        = rtc_targets,
		cb_body_names      = cb_body_names,
		gen_nested         = gen_nested,
		have_walrus        = have_walrus,
		p_rtc_made         = p_rtc_made,
	}
}

par_apply_ro_snap :: proc(snap: ^Par_Ro_Snapshot) {
	source = snap.source
	source_path = snap.source_path
	source_units = snap.source_units
	source_is_combined = snap.source_is_combined
	nodes = snap.nodes
	extra = snap.extra
	intern_names = snap.intern_names
	cdef_target = snap.cdef_target
	deco_base = snap.deco_base
	deco_owner = snap.deco_owner
	rtc_targets = snap.rtc_targets
	cb_body_names = snap.cb_body_names
	gen_nested = snap.gen_nested
	have_walrus = snap.have_walrus
	p_rtc_made = snap.p_rtc_made
}

Fe_Saved_State :: struct {
	ro:          Par_Ro_Snapshot,
	intern_map:  map[string]u32,
	tokens:      #soa[dynamic]Token,
	module_root: u32,
	p_hoisted:   [dynamic]u32,
	p_pending:   [dynamic]u32,
	p_breaks:    [dynamic]u32,
	p_modhoist:  [dynamic]u32,
	p_lam_hoist: [dynamic]Lam_Hoist,
	p_stat_attr: [dynamic]u32,
	p_stat_cls:  map[u32]bool,
	p_ann_text:  map[u32]u32,
	pm_args:     map[u32][]u32,
	cv_scopes:   [dynamic]^Cv_Scope,
	cv_scope_of: map[u32]int,
	cv_shadow:   [dynamic]u32,
	cv_lifted:   [dynamic]u32,
	cv_dyn_lam:  map[u32]bool,
	rn_bound:    [dynamic]u32,
	rn_keys:     [dynamic]u32,
	rn_uncond:   [dynamic]u32,
	rn_anns:     [dynamic][2]u32,
	rn_skip:     map[u32]bool,
}

fe_save_state :: proc() -> Fe_Saved_State {
	return Fe_Saved_State {
		ro          = par_capture_ro_snap(),
		intern_map  = intern_map,
		tokens      = tokens,
		module_root = module_root,
		p_hoisted   = p_hoisted,
		p_pending   = p_pending,
		p_breaks    = p_breaks,
		p_modhoist  = p_modhoist,
		p_lam_hoist = p_lam_hoist_list,
		p_stat_attr = p_static_attrs,
		p_stat_cls  = p_static_classes,
		p_ann_text  = p_ann_text,
		pm_args     = pm_match_args,
		cv_scopes   = cv_scopes,
		cv_scope_of = cv_scope_of,
		cv_shadow   = cv_shadow,
		cv_lifted   = cv_lifted,
		cv_dyn_lam  = cv_dyn_lambda,
		rn_bound    = rn_bound,
		rn_keys     = rn_keys,
		rn_uncond   = rn_uncond,
		rn_anns     = rn_anns,
		rn_skip     = rn_skip,
	}
}

fe_restore_state :: proc(s: ^Fe_Saved_State) {
	par_apply_ro_snap(&s.ro)
	intern_map = s.intern_map
	tokens = s.tokens
	module_root = s.module_root
	p_hoisted = s.p_hoisted
	p_pending = s.p_pending
	p_breaks = s.p_breaks
	p_modhoist = s.p_modhoist
	p_lam_hoist_list = s.p_lam_hoist
	p_static_attrs = s.p_stat_attr
	p_static_classes = s.p_stat_cls
	p_ann_text = s.p_ann_text
	pm_match_args = s.pm_args
	cv_scopes = s.cv_scopes
	cv_scope_of = s.cv_scope_of
	cv_shadow = s.cv_shadow
	cv_lifted = s.cv_lifted
	cv_dyn_lambda = s.cv_dyn_lam
	rn_bound = s.rn_bound
	rn_keys = s.rn_keys
	rn_uncond = s.rn_uncond
	rn_anns = s.rn_anns
	rn_skip = s.rn_skip
}

FE_WORKER_ARRAY_RESERVE :: uint(64 * mem.Megabyte)

fe_worker_arenas_init: bool
fe_node_arenas:        [PAR_MAX_WORKERS]vmem.Arena
fe_extra_arenas:       [PAR_MAX_WORKERS]vmem.Arena

fe_ensure_worker_arenas :: proc() {
	if fe_worker_arenas_init {
		return
	}
	n := par_worker_count()
	for w in 0 ..< n {
		arena_check(vmem.arena_init_static(&fe_node_arenas[w], FE_WORKER_ARRAY_RESERVE))
		arena_check(vmem.arena_init_static(&fe_extra_arenas[w], FE_WORKER_ARRAY_RESERVE))
		fe_node_arenas[w].flags += {.Single_Thread}
		fe_extra_arenas[w].flags += {.Single_Thread}
	}
	fe_worker_arenas_init = true
}

fe_destroy_worker_arenas :: proc() {
	if !fe_worker_arenas_init {
		return
	}
	n := par_worker_count()
	for w in 0 ..< n {
		vmem.arena_destroy(&fe_node_arenas[w])
		vmem.arena_destroy(&fe_extra_arenas[w])
	}
	fe_worker_arenas_init = false
}

fe_reset_worker_parser_state :: proc(worker_id: int) {
	vmem.arena_free_all(&fe_node_arenas[worker_id])
	vmem.arena_free_all(&fe_extra_arenas[worker_id])
	nodes = make([dynamic]Node, 0, 1024, vmem.arena_allocator(&fe_node_arenas[worker_id]))
	extra = make([dynamic]u32, 0, 1024, vmem.arena_allocator(&fe_extra_arenas[worker_id]))
	append(&nodes, Node{})
	append(&extra, 0)
	intern_names = make([dynamic]string, 0, 128)
	intern_map = make(map[string]u32, 128)
	names_init()
	tokens = {}
	module_root = 0
	source_units = {}
	source_is_combined = false

	p_hoisted = {}
	p_pending = {}
	p_breaks = {}
	p_modhoist = {}
	p_lam_hoist_list = {}
	p_static_attrs = {}
	p_static_classes = {}
	pm_match_args = {}
	cv_scopes = {}
	cv_scope_of = {}
	cv_shadow = {}
	cv_lifted = {}
	cv_dyn_lambda = {}
	cv_any_dyn = false
	cv_rewriting = false
	cv_unknown = false
	cv_unknown_pos = 0
	cv_si = 0
	cv_top = 0
	cv_lc_depth = 0
	rn_prefix = ""
	rn_bound = {}
	rn_keys = {}
	rn_uncond = {}
	rn_ns_var = 0
	rn_anns = {}
	rn_skip = {}

	cdef_target = {}
	deco_base = {}
	deco_owner = {}
	rtc_targets = {}
	cb_body_names = {}
	gen_nested = {}
	have_walrus = false
	p_rtc_made = false

	p_in_async = false
	p_async_def = false
	p_comp_await_depth = 0
	p_bad_await_pos = 0
	p_bad_await_is_comp = false
	p_await_count = 0
	p_with_async = false
	p_class_decorated = false
	p_rt_cls = 0
	p_rt_depth = 0
	p_lambda_hoists = 0
	p_lambda_hoist_pos = 0
	p_in_lambda = 0
	p_lambda_hoist_what = 0
	p_fused_at = -1
	p_cur_class = 0
	p_used_super = false
	p_cur_self = 0
	p_cls_fn_depth = 0
	p_gen = false
	p_gen_nested = false
}

fe_parse_one_file :: proc(worker_id: int, path: string) -> ^Par_Parsed_File {
	persist_alloc := par_persist_allocator(worker_id)
	pf := new(Par_Parsed_File)
	pf.path = path

	data, read_err := os.read_entire_file(path, persist_alloc)
	if read_err != nil {
		pf.has_err = true
		pf.err_is_read = true
		return pf
	}
	pf.data = data

	saved := fe_save_state()
	defer fe_restore_state(&saved)

	fe_reset_worker_parser_state(worker_id)
	defer {
		vmem.arena_free_all(&fe_node_arenas[worker_id])
		vmem.arena_free_all(&fe_extra_arenas[worker_id])
	}
	source = data
	source_path = path
	source_is_combined = false

	catch := Fe_Err_Catch{active = true}
	prev_catch := fe_err_catch
	fe_err_catch = &catch
	defer fe_err_catch = prev_catch

	if libc.setjmp(&catch.jmp) != 0 {
		catch.active = false
		pf.has_err = true
		pf.err_pos = catch.pos
		pf.err_msg = strings.clone(catch.message, persist_alloc)
		return pf
	}

	check_source_bytes(data)
	tokens = lex(data)
	parse()
	catch.active = false

	pf.root = module_root
	pf.local_nodes = slice.clone(nodes[:])
	pf.local_extra = slice.clone(extra[:])
	pf.local_strings = intern_names[:]
	pf.have_walrus = have_walrus
	pf.p_rtc_made = p_rtc_made

	if len(cdef_target) > 0 {
		arr := make([][2]u32, len(cdef_target))
		k := 0
		for a, b in cdef_target {
			arr[k] = {a, b}
			k += 1
		}
		pf.cdef_target = arr
	}
	if len(deco_base) > 0 {
		arr := make([]Fe_Str_Entry, len(deco_base))
		k := 0
		for a, b in deco_base {
			arr[k] = {a, b}
			k += 1
		}
		pf.deco_base = arr
	}
	if len(deco_owner) > 0 {
		arr := make([]Fe_Str_Entry, len(deco_owner))
		k := 0
		for a, b in deco_owner {
			arr[k] = {a, b}
			k += 1
		}
		pf.deco_owner = arr
	}
	if len(rtc_targets) > 0 {
		arr := make([]u32, len(rtc_targets))
		k := 0
		for a in rtc_targets {
			arr[k] = a
			k += 1
		}
		pf.rtc_targets = arr
	}
	if len(cb_body_names) > 0 {
		arr := make([]u32, len(cb_body_names))
		k := 0
		for a in cb_body_names {
			arr[k] = a
			k += 1
		}
		pf.cb_body_names = arr
	}
	if len(gen_nested) > 0 {
		arr := make([]u32, len(gen_nested))
		k := 0
		for a in gen_nested {
			arr[k] = a
			k += 1
		}
		pf.gen_nested = arr
	}
	return pf
}

// Remap a local `extra` list of plain node ids (guarded by `done_extra` so any shared list ref is remapped once).
fe_remap_node_list :: proc(local_ref: u32, node_off: u32, extra_off: u32, done_extra: []bool) -> u32 {
	if local_ref == 0 {
		return 0
	}
	gref := local_ref + extra_off
	if !done_extra[local_ref] {
		done_extra[local_ref] = true
		count := extra[gref]
		for i in u32(0) ..< count {
			v := extra[gref + 1 + i]
			if v != 0 {
				extra[gref + 1 + i] = v + node_off
			}
		}
	}
	return gref
}

// Remap a local `extra` list of 3n parameter words: (name_id, ann_or_default_node, sym_id_0).
fe_remap_param_list :: proc(local_ref: u32, node_off: u32, extra_off: u32, smap: []u32, done_extra: []bool) -> u32 {
	if local_ref == 0 {
		return 0
	}
	gref := local_ref + extra_off
	if !done_extra[local_ref] {
		done_extra[local_ref] = true
		count := extra[gref]
		for i := u32(0); i + 2 < count; i += 3 {
			nm := extra[gref + 1 + i]
			if nm != 0 {
				extra[gref + 1 + i] = smap[nm]
			}
			w := extra[gref + 1 + i + 1]
			if w != 0 {
				extra[gref + 1 + i + 1] = w + node_off
			}
		}
	}
	return gref
}

// Remap a local `extra` list of 2n (string_id, string_id) pairs (Import / Import_From items).
fe_remap_str_pairs :: proc(local_ref: u32, extra_off: u32, smap: []u32, done_extra: []bool) -> u32 {
	if local_ref == 0 {
		return 0
	}
	gref := local_ref + extra_off
	if !done_extra[local_ref] {
		done_extra[local_ref] = true
		count := extra[gref]
		for i in u32(0) ..< count {
			v := extra[gref + 1 + i]
			if v != 0 {
				extra[gref + 1 + i] = smap[v]
			}
		}
	}
	return gref
}

// Remap a local `extra` list of 2n (string_id, node_id) pairs (Call keyword args).
fe_remap_kw_list :: proc(local_ref: u32, node_off: u32, extra_off: u32, smap: []u32, done_extra: []bool) -> u32 {
	if local_ref == 0 {
		return 0
	}
	gref := local_ref + extra_off
	if !done_extra[local_ref] {
		done_extra[local_ref] = true
		count := extra[gref]
		for i := u32(0); i + 1 < count; i += 2 {
			k := extra[gref + 1 + i]
			if k != 0 {
				extra[gref + 1 + i] = smap[k]
			}
			v := extra[gref + 1 + i + 1]
			if v != 0 {
				extra[gref + 1 + i + 1] = v + node_off
			}
		}
	}
	return gref
}

// Remap a local `extra` list of 2n (Op, node_id) pairs (Compare operands).
fe_remap_cmp_list :: proc(local_ref: u32, node_off: u32, extra_off: u32, done_extra: []bool) -> u32 {
	if local_ref == 0 {
		return 0
	}
	gref := local_ref + extra_off
	if !done_extra[local_ref] {
		done_extra[local_ref] = true
		count := extra[gref]
		for i := u32(1); i < count; i += 2 {
			v := extra[gref + 1 + i]
			if v != 0 {
				extra[gref + 1 + i] = v + node_off
			}
		}
	}
	return gref
}

fe_rn :: proc(v: u32, off: u32) -> u32 {
	return v + off if v != 0 else 0
}

fe_rs :: proc(v: u32, smap: []u32) -> u32 {
	return smap[v] if v != 0 else 0
}

// Merge one worker-parsed file into the main thread's canonical global `nodes`, `extra`, `intern_names`,
// and parser metadata tables. Returns the global `Module` node index.
fe_merge_parsed_file :: proc(pf: ^Par_Parsed_File) -> u32 {
	smap := make([]u32, len(pf.local_strings), context.temp_allocator)
	for s, i in pf.local_strings {
		if i == 0 {
			smap[0] = 0
		} else {
			smap[i] = intern(s)
		}
	}

	node_off := u32(len(nodes)) - 1
	extra_off := u32(len(extra)) - 1
	if len(pf.local_extra) > 1 {
		append(&extra, ..pf.local_extra[1:])
	}
	done_extra := make([]bool, len(pf.local_extra), context.temp_allocator)

	n_start := len(nodes)
	if len(pf.local_nodes) > 1 {
		append(&nodes, ..pf.local_nodes[1:])
	}
	for gi in n_start ..< len(nodes) {
		nd := &nodes[gi]
		switch nd.kind {
		case .Invalid, .Float_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit, .Break, .Continue, .Pass:
			// no node/list/string refs
		case .Int_Lit:
			if .Big_Lit in nd.flags {
				nd.c = fe_rs(nd.c, smap)
			}
		case .Str_Lit:
			nd.a = fe_rs(nd.a, smap)
		case .Name:
			nd.a = fe_rs(nd.a, smap)
		case .Unary, .Starred, .Expr_Stmt, .Return:
			nd.a = fe_rn(nd.a, node_off)
		case .Binary, .Bool_Op, .Subscript, .Aug_Assign, .Assert, .Walrus, .Super, .Raise, .Param_Default:
			nd.a = fe_rn(nd.a, node_off)
			nd.b = fe_rn(nd.b, node_off)
		case .If_Exp, .Slice, .Ann_Assign:
			nd.a = fe_rn(nd.a, node_off)
			nd.b = fe_rn(nd.b, node_off)
			nd.c = fe_rn(nd.c, node_off)
		case .Compare:
			nd.a = fe_rn(nd.a, node_off)
			nd.b = fe_remap_cmp_list(nd.b, node_off, extra_off, done_extra)
		case .Call:
			nd.a = fe_rn(nd.a, node_off)
			nd.b = fe_remap_node_list(nd.b, node_off, extra_off, done_extra)
			nd.c = fe_remap_kw_list(nd.c, node_off, extra_off, smap, done_extra)
		case .Module, .List_Display, .Tuple_Display, .Dict_Display, .Set_Display, .Del:
			nd.a = fe_remap_node_list(nd.a, node_off, extra_off, done_extra)
		case .Assign:
			nd.a = fe_rn(nd.a, node_off)
			nd.b = fe_rn(nd.b, node_off)
			nd.c = fe_remap_node_list(nd.c, node_off, extra_off, done_extra)
		case .If:
			nd.a = fe_rn(nd.a, node_off)
			nd.b = fe_remap_node_list(nd.b, node_off, extra_off, done_extra)
			nd.c = fe_remap_node_list(nd.c, node_off, extra_off, done_extra)
		case .While:
			nd.a = fe_rn(nd.a, node_off)
			nd.b = fe_remap_node_list(nd.b, node_off, extra_off, done_extra)
		case .For:
			nd.a = fe_rn(nd.a, node_off)
			nd.b = fe_rn(nd.b, node_off)
			nd.c = fe_remap_node_list(nd.c, node_off, extra_off, done_extra)
		case .Func_Def:
			nd.a = fe_rs(nd.a, smap)
			nd.b = fe_remap_param_list(nd.b, node_off, extra_off, smap, done_extra)
			nd.c = fe_remap_node_list(nd.c, node_off, extra_off, done_extra)
			nd.d = fe_rn(nd.d, node_off)
		case .Lambda:
			nd.a = fe_remap_param_list(nd.a, node_off, extra_off, smap, done_extra)
			nd.b = fe_rn(nd.b, node_off)
		case .Attribute:
			nd.a = fe_rn(nd.a, node_off)
			nd.b = fe_rs(nd.b, smap)
		case .List_Comp, .Gen_Exp:
			nd.a = fe_rn(nd.a, node_off)
			nd.b = fe_remap_node_list(nd.b, node_off, extra_off, done_extra)
		case .Comp_For:
			nd.a = fe_rn(nd.a, node_off)
			nd.b = fe_rn(nd.b, node_off)
			nd.c = fe_remap_node_list(nd.c, node_off, extra_off, done_extra)
		case .Class_Def:
			nd.a = fe_rs(nd.a, smap)
			nd.b = fe_remap_node_list(nd.b, node_off, extra_off, done_extra)
			nd.e = fe_remap_node_list(nd.e, node_off, extra_off, done_extra)
		case .Import:
			nd.a = fe_remap_str_pairs(nd.a, extra_off, smap, done_extra)
		case .Import_From:
			nd.a = fe_rs(nd.a, smap)
			nd.c = fe_remap_str_pairs(nd.c, extra_off, smap, done_extra)
		case .Try:
			nd.a = fe_remap_node_list(nd.a, node_off, extra_off, done_extra)
			nd.b = fe_remap_node_list(nd.b, node_off, extra_off, done_extra)
			nd.c = fe_remap_node_list(nd.c, node_off, extra_off, done_extra)
			nd.d = fe_remap_node_list(nd.d, node_off, extra_off, done_extra)
		case .Except_Handler:
			nd.a = fe_rn(nd.a, node_off)
			nd.b = fe_rs(nd.b, smap)
			nd.c = fe_remap_node_list(nd.c, node_off, extra_off, done_extra)
		}
	}

	if pf.have_walrus {
		have_walrus = true
	}
	if pf.p_rtc_made {
		p_rtc_made = true
	}
	for e in pf.cdef_target {
		cdef_target[smap[e[0]]] = smap[e[1]]
	}
	for e in pf.deco_base {
		deco_base[smap[e.key]] = strings.clone(e.val)
	}
	for e in pf.deco_owner {
		deco_owner[smap[e.key]] = strings.clone(e.val)
	}
	for a in pf.rtc_targets {
		rtc_targets[smap[a]] = true
	}
	for a in pf.cb_body_names {
		cb_body_names[smap[a]] = true
	}
	for a in pf.gen_nested {
		gen_nested[smap[a]] = true
	}
	return fe_rn(pf.root, node_off)
}

// ---------------------------------------------------------------------------
// Wave / frontier static import discovery + parallel parse dispatch
// ---------------------------------------------------------------------------

ld_preparsed: map[string]^Par_Parsed_File
ld_wave_pkgs:       map[string]Wave_Pkg_Info
ld_wave_seen_paths: map[string]struct{}

Wave_Pkg_Info :: struct {
	name:        string,
	pkg:         string, // __package__ for relative imports inside this module
	dir:         string,
	is_package:  bool,
	is_ns:       bool,
	ns_dirs:     []string,
}

Wave_Task :: struct {
	path: string,
	info: Wave_Pkg_Info,
}

Wave_Exec_Ctx :: struct {
	tasks:   []Wave_Task,
	results: []^Par_Parsed_File,
}

fe_wave_worker :: proc(worker_id: int, start: int, end: int, user_data: rawptr) {
	ctx := (^Wave_Exec_Ctx)(user_data)
	for i in start ..< end {
		ctx.results[i] = fe_parse_one_file(worker_id, ctx.tasks[i].path)
	}
}

wave_list_get :: proc(ex: []u32, ref: u32) -> []u32 {
	if ref == 0 || int(ref) >= len(ex) {
		return nil
	}
	count := ex[ref]
	return ex[ref + 1:ref + 1 + count]
}

wave_resolve_dotted :: proc(
	full_name: string,
	pkgs: ^map[string]Wave_Pkg_Info,
	seen_paths: ^map[string]struct{},
	next_wave: ^[dynamic]Wave_Task,
) {
	if full_name == "" {
		return
	}
	parts := strings.split(full_name, ".", context.temp_allocator)
	cur_name := ""
	parent_info: Wave_Pkg_Info
	has_parent := false

	for seg, si in parts {
		if seg == "" {
			return
		}
		cur_name = seg if si == 0 else strings.concatenate({cur_name, ".", seg}, context.temp_allocator)
		if existing, ok := pkgs[cur_name]; ok {
			parent_info = existing
			has_parent = true
			continue
		}
		f: Ld_Found
		if si == 0 {
			if native_module_known(seg) && ld_find_before_lib(seg).kind == .None {
				return
			}
			f = ld_find_top(seg)
			if pybridge_enabled && (f.kind == .Extension || (f.kind == .Package && f.third_party && ld_pkg_has_ext(f.dir))) {
				return
			}
		} else {
			if !has_parent || !parent_info.is_package {
				return
			}
			if !parent_info.is_ns {
				f = ld_find_in(parent_info.dir, seg)
			} else {
				ns_dirs := make([dynamic]string, 0, 2, context.temp_allocator)
				ns_tp := make([dynamic]bool, 0, 2, context.temp_allocator)
				ns_seen := make([dynamic]os.File_Info, 0, 2, context.temp_allocator)
				f = ld_find_in_dirs(parent_info.ns_dirs, seg, false, &ns_dirs, &ns_tp, &ns_seen)
				if f.kind == .None && len(ns_dirs) > 0 {
					f = Ld_Found{kind = .Namespace, path = ns_dirs[0], dir = ns_dirs[0], dirs = ns_dirs}
				}
			}
		}
		if f.kind == .None || f.kind == .Extension {
			return
		}
		owned_name := strings.clone(cur_name)
		info := Wave_Pkg_Info {
			name       = owned_name,
			dir        = f.dir,
			is_package = f.kind == .Package || f.kind == .Namespace,
			is_ns      = f.kind == .Namespace,
		}
		if info.is_package {
			info.pkg = owned_name
			if f.kind == .Namespace && len(f.dirs) > 0 {
				dcopy := make([]string, len(f.dirs))
				copy(dcopy, f.dirs[:])
				info.ns_dirs = dcopy
			}
		} else {
			dot := strings.last_index_byte(owned_name, '.')
			info.pkg = owned_name[:dot] if dot >= 0 else ""
		}
		pkgs[owned_name] = info
		parent_info = info
		has_parent = true

		if (f.kind == .File || f.kind == .Package) && f.path != "" {
			if f.path not_in seen_paths^ {
				seen_paths[f.path] = {}
				append(next_wave, Wave_Task{path = f.path, info = info})
			}
		}
	}
}

wave_relative_target :: proc(pkg: string, level: int, mod_name: string) -> string {
	if level <= 0 {
		return mod_name
	}
	if pkg == "" {
		return ""
	}
	base := pkg
	for step := 1; step < level; step += 1 {
		dot := strings.last_index_byte(base, '.')
		if dot < 0 {
			return ""
		}
		base = base[:dot]
	}
	if mod_name == "" {
		return base
	}
	return strings.concatenate({base, ".", mod_name}, context.temp_allocator)
}

// Returns 0 = unknown, 1 = always false, 2 = always true for static prefetch branch pruning.
wave_guard_eval :: proc(nds: []Node, ex: []u32, strs: []string, cond: u32, is_main: bool, consts: ^map[string]int = nil) -> int {
	if cond == 0 || int(cond) >= len(nds) {
		return 0
	}
	c := nds[cond]
	if c.kind == .Bool_Lit {
		return 2 if c.a != 0 else 1
	}
	if c.kind == .Int_Lit && .Big_Lit not_in c.flags && c.a == 0 && c.b == 0 {
		return 1
	}
	if c.kind == .Unary && c.op == .Not {
		sub := wave_guard_eval(nds, ex, strs, c.a, is_main, consts)
		if sub == 1 { return 2 }
		if sub == 2 { return 1 }
		return 0
	}
	if c.kind == .Bool_Op {
		l := wave_guard_eval(nds, ex, strs, c.a, is_main, consts)
		r := wave_guard_eval(nds, ex, strs, c.b, is_main, consts)
		if c.op == .And {
			if l == 1 || r == 1 { return 1 }
			if l == 2 && r == 2 { return 2 }
		} else if c.op == .Or {
			if l == 2 || r == 2 { return 2 }
			if l == 1 && r == 1 { return 1 }
		}
		return 0
	}
	if c.kind == .Name && int(c.a) < len(strs) {
		nm := strs[c.a]
		if nm == "TYPE_CHECKING" {
			return 1
		}
		if consts != nil {
			if v, ok := consts^[nm]; ok {
				return v
			}
		}
	}
	if c.kind == .Attribute && int(c.b) < len(strs) && strs[c.b] == "TYPE_CHECKING" {
		return 1
	}
	plat := "linux"
	when ODIN_OS == .Darwin { plat = "darwin" } else when ODIN_OS == .Windows { plat = "win32" }
	os_nm := "posix"
	when ODIN_OS == .Windows { os_nm = "nt" }
	if c.kind == .Call && c.c == 0 && int(c.a) < len(nds) && nds[c.a].kind == .Attribute &&
	   int(nds[c.a].b) < len(strs) && strs[nds[c.a].b] == "startswith" {
		recv := nds[nds[c.a].a]
		if recv.kind == .Attribute && int(recv.a) < len(nds) && nds[recv.a].kind == .Name &&
		   int(recv.a) < len(nds) && int(nds[recv.a].a) < len(strs) && int(recv.b) < len(strs) {
			base := strs[nds[recv.a].a]
			attr := strs[recv.b]
			if (base == "sys" || base == "_sys") && attr == "platform" {
				args := wave_list_get(ex, c.b)
				if len(args) == 1 && int(args[0]) < len(nds) {
					sa := nds[args[0]]
					if sa.kind == .Str_Lit && int(sa.a) < len(strs) {
						return 2 if strings.has_prefix(plat, strs[sa.a]) else 1
					}
					if sa.kind == .Tuple_Display {
						items := wave_list_get(ex, sa.a)
						all_str := len(items) > 0
						matched := false
						for it in items {
							if int(it) >= len(nds) || nds[it].kind != .Str_Lit || int(nds[it].a) >= len(strs) {
								all_str = false
								break
							}
							if strings.has_prefix(plat, strs[nds[it].a]) {
								matched = true
							}
						}
						if all_str {
							return 2 if matched else 1
						}
					}
				}
			}
		}
	}
	if c.kind == .Compare {
		lhs := nds[c.a]
		ops := wave_list_get(ex, c.b)
		if len(ops) == 2 && int(ops[1]) < len(nds) && lhs.kind == .Attribute && int(lhs.a) < len(nds) &&
		   nds[lhs.a].kind == .Name && int(nds[lhs.a].a) < len(strs) && int(lhs.b) < len(strs) {
			base := strs[nds[lhs.a].a]
			attr := strs[lhs.b]
			rhs := nds[ops[1]]
			op := Op(ops[0])
			cur_val := ""
			if (base == "sys" || base == "_sys") && attr == "platform" {
				cur_val = plat
			} else if (base == "os" || base == "_os") && attr == "name" {
				cur_val = os_nm
			}
			if cur_val != "" {
				if (op == .Eq || op == .Ne) && rhs.kind == .Str_Lit && int(rhs.a) < len(strs) {
					eq := cur_val == strs[rhs.a]
					res := eq if op == .Eq else !eq
					return 2 if res else 1
				}
				if (op == .In || op == .Not_In) && (rhs.kind == .Tuple_Display || rhs.kind == .List_Display || rhs.kind == .Set_Display) {
					items := wave_list_get(ex, rhs.a)
					all_str := len(items) > 0
					found := false
					for it in items {
						if int(it) >= len(nds) || nds[it].kind != .Str_Lit || int(nds[it].a) >= len(strs) {
							all_str = false
							break
						}
						if cur_val == strs[nds[it].a] {
							found = true
						}
					}
					if all_str {
						res := found if op == .In else !found
						return 2 if res else 1
					}
				}
			}
			if (base == "sys" || base == "_sys") && attr == "version_info" && rhs.kind == .Tuple_Display {
				items := wave_list_get(ex, rhs.a)
				if len(items) == 2 && int(items[0]) < len(nds) && int(items[1]) < len(nds) {
					m0, m1 := nds[items[0]], nds[items[1]]
					if m0.kind == .Int_Lit && .Big_Lit not_in m0.flags && m1.kind == .Int_Lit && .Big_Lit not_in m1.flags {
						maj := i64(m0.a)
						min := i64(m1.a)
						cmp := 0
						if 3 < maj { cmp = -1 } else if 3 > maj { cmp = 1 } else if 15 < min { cmp = -1 } else if 15 > min { cmp = 1 }
						#partial switch op {
						case .Lt: return 2 if cmp < 0 else 1
						case .Le: return 2 if cmp <= 0 else 1
						case .Gt: return 2 if cmp > 0 else 1
						case .Ge: return 2 if cmp >= 0 else 1
						case .Eq: return 2 if cmp == 0 else 1
						case .Ne: return 2 if cmp != 0 else 1
						}
					}
				}
			}
		}
		if lhs.kind == .Name && int(lhs.a) < len(strs) && strs[lhs.a] == "__name__" && len(ops) == 2 &&
		   (Op(ops[0]) == .Eq || Op(ops[0]) == .Ne) && int(ops[1]) < len(nds) {
			rhs := nds[ops[1]]
			if rhs.kind == .Str_Lit && int(rhs.a) < len(strs) && strs[rhs.a] == "__main__" {
				eq := is_main
				res := eq if Op(ops[0]) == .Eq else !eq
				return 2 if res else 1
			}
		}
	}
	return 0
}

// True when a `try:` body only imports native modules whose requested names are all known
// exports of NATIVE_MODULES, so the `except ImportError:` fallback will not run during prefetch.
wave_try_body_known_native :: proc(nds: []Node, ex: []u32, strs: []string, ref: u32) -> bool {
	stmts := wave_list_get(ex, ref)
	if len(stmts) == 0 {
		return false
	}
	for s in stmts {
		if s == 0 || int(s) >= len(nds) {
			return false
		}
		nd := nds[s]
		if nd.kind == .Import {
			words := wave_list_get(ex, nd.a)
			if len(words) < 2 {
				return false
			}
			for i := 0; i + 1 < len(words); i += 2 {
				if int(words[i]) >= len(strs) || native_find(strs[words[i]]) < 0 {
					return false
				}
			}
		} else if nd.kind == .Import_From {
			if nd.b != 0 || nd.a == 0 || int(nd.a) >= len(strs) {
				return false
			}
			idx := native_find(strs[nd.a])
			if idx < 0 {
				return false
			}
			if nd.d == 0 {
				words := wave_list_get(ex, nd.c)
				for i := 0; i + 1 < len(words); i += 2 {
					if int(words[i]) >= len(strs) {
						return false
					}
					aname := strs[words[i]]
					found := false
					for e in NATIVE_MODULES[idx].exports {
						if e == aname { found = true; break }
					}
					if !found {
						for h in NATIVE_MODULES[idx].hidden {
							if h == aname { found = true; break }
						}
					}
					if !found {
						return false
					}
				}
			}
		} else {
			return false
		}
	}
	return true
}

wave_extract_stmts :: proc(
	nds: []Node,
	ex: []u32,
	strs: []string,
	ref: u32,
	pkg: string,
	pkgs: ^map[string]Wave_Pkg_Info,
	seen_paths: ^map[string]struct{},
	next_wave: ^[dynamic]Wave_Task,
	is_main := false,
	consts: ^map[string]int = nil,
) {
	local_consts: map[string]int
	cmap := consts
	if cmap == nil {
		cmap = &local_consts
	}
	defer delete(local_consts)
	for s in wave_list_get(ex, ref) {
		if s == 0 || int(s) >= len(nds) {
			continue
		}
		nd := nds[s]
		#partial switch nd.kind {
		case .Assign:
			if nd.c == 0 && int(nd.a) < len(nds) && nds[nd.a].kind == .Name && int(nds[nd.a].a) < len(strs) {
				nm := strs[nds[nd.a].a]
				v := wave_guard_eval(nds, ex, strs, nd.b, is_main, cmap)
				if v != 0 {
					cmap^[nm] = v
				} else {
					delete_key(cmap, nm)
				}
			}
		case .Import:
			if .Lazy in nd.flags {
				continue
			}
			words := wave_list_get(ex, nd.a)
			for i := 0; i + 1 < len(words); i += 2 {
				if int(words[i]) < len(strs) {
					wave_resolve_dotted(strs[words[i]], pkgs, seen_paths, next_wave)
				}
			}
		case .Import_From:
			if .Lazy in nd.flags {
				continue
			}
			mod_name := strs[nd.a] if (nd.a != 0 && int(nd.a) < len(strs)) else ""
			base := wave_relative_target(pkg, int(nd.b), mod_name)
			if base == "" {
				continue
			}
			wave_resolve_dotted(base, pkgs, seen_paths, next_wave)
			if nd.d == 0 {
				words := wave_list_get(ex, nd.c)
				for i := 0; i + 1 < len(words); i += 2 {
					if words[i] != 0 && int(words[i]) < len(strs) {
						sub := strings.concatenate({base, ".", strs[words[i]]}, context.temp_allocator)
						wave_resolve_dotted(sub, pkgs, seen_paths, next_wave)
					}
				}
			}
		case .If:
			switch wave_guard_eval(nds, ex, strs, nd.a, is_main, cmap) {
			case 1:
				wave_extract_stmts(nds, ex, strs, nd.c, pkg, pkgs, seen_paths, next_wave, is_main, cmap)
			case 2:
				wave_extract_stmts(nds, ex, strs, nd.b, pkg, pkgs, seen_paths, next_wave, is_main, cmap)
			case:
				wave_extract_stmts(nds, ex, strs, nd.b, pkg, pkgs, seen_paths, next_wave, is_main, cmap)
				wave_extract_stmts(nds, ex, strs, nd.c, pkg, pkgs, seen_paths, next_wave, is_main, cmap)
			}
		case .While:
			wave_extract_stmts(nds, ex, strs, nd.b, pkg, pkgs, seen_paths, next_wave, is_main, cmap)
		case .For:
			wave_extract_stmts(nds, ex, strs, nd.c, pkg, pkgs, seen_paths, next_wave, is_main, cmap)
		case .Try:
			wave_extract_stmts(nds, ex, strs, nd.a, pkg, pkgs, seen_paths, next_wave, is_main, cmap)
			if !wave_try_body_known_native(nds, ex, strs, nd.a) {
				for h in wave_list_get(ex, nd.b) {
					if h != 0 && int(h) < len(nds) {
						wave_extract_stmts(nds, ex, strs, nds[h].c, pkg, pkgs, seen_paths, next_wave, is_main, cmap)
					}
				}
			}
			wave_extract_stmts(nds, ex, strs, nd.c, pkg, pkgs, seen_paths, next_wave, is_main, cmap)
			wave_extract_stmts(nds, ex, strs, nd.d, pkg, pkgs, seen_paths, next_wave, is_main, cmap)
		}
	}
}

// Discover and parse all statically reachable module-level Python files in parallel waves
// starting from the main file's already-parsed AST. Zero threads are started if fewer than 2
// files are discovered in any wave.
ld_prefetch_waves :: proc(main_root: u32, main_path: string) {
	clear(&ld_preparsed)
	clear(&ld_wave_pkgs)
	clear(&ld_wave_seen_paths)
	if par_worker_count() <= 1 {
		return
	}
	if main_path != "" {
		ld_wave_seen_paths[main_path] = {}
	}
	wave := make([dynamic]Wave_Task, 0, 32)
	wave_extract_stmts(nodes[:], extra[:], intern_names[:], nodes[main_root].a, "", &ld_wave_pkgs, &ld_wave_seen_paths, &wave, true)
	ld_run_prefetch_waves(&wave)
}

ld_run_prefetch_waves :: proc(wave: ^[dynamic]Wave_Task) {
	if len(wave^) == 0 {
		return
	}
	fe_ensure_worker_arenas()
	next_wave := make([dynamic]Wave_Task, 0, 64)
	for len(wave^) > 0 {
		results := make([]^Par_Parsed_File, len(wave^))
		ctx := Wave_Exec_Ctx {
			tasks   = wave^[:],
			results = results,
		}
		par_for(len(wave^), 2, 1, .Stage, &ctx, fe_wave_worker, false)

		clear(&next_wave)
		for task, i in wave^ {
			pf := results[i]
			if pf == nil {
				continue
			}
			ld_preparsed[task.path] = pf
			if !pf.has_err && pf.root != 0 && int(pf.root) < len(pf.local_nodes) {
				wave_extract_stmts(
					pf.local_nodes,
					pf.local_extra,
					pf.local_strings,
					pf.local_nodes[pf.root].a,
					task.info.pkg,
					&ld_wave_pkgs,
					&ld_wave_seen_paths,
					&next_wave,
				)
			}
		}
		clear(wave)
		append(wave, ..next_wave[:])
		free_all(context.temp_allocator)
	}
}

// Discover and parse imports inside newly reachable function bodies (during ld_fixpoint) in parallel
// waves, so lazy in-function imports across large packages (rich/textual/stdlib) never fall back to
// single-threaded parsing.
ld_prefetch_funcs :: proc(func_indices: []int) {
	if par_worker_count() <= 1 || len(func_indices) == 0 {
		return
	}
	wave := make([dynamic]Wave_Task, 0, 16)
	for fi in func_indices {
		f := ld_funcs[fi]
		pkg := ld_modules[f.mi].pkg
		wave_extract_stmts(nodes[:], extra[:], intern_names[:], nodes[f.node].c, pkg, &ld_wave_pkgs, &ld_wave_seen_paths, &wave)
	}
	if len(wave) >= 2 {
		ld_run_prefetch_waves(&wave)
	}
}

// Discover and parse targets of newly demanded PEP 810 lazy import statements in parallel waves.
ld_prefetch_lazy_sites :: proc(sites: []int) {
	if par_worker_count() <= 1 || len(sites) == 0 {
		return
	}
	wave := make([dynamic]Wave_Task, 0, 16)
	for si in sites {
		ls := ld_deferred_lazy[si]
		pkg := ld_modules[ls.ctx.mi].pkg
		nd := nodes[ls.stmt]
		if nd.kind == .Import {
			words := wave_list_get(extra[:], nd.a)
			for i := 0; i + 1 < len(words); i += 2 {
				if int(words[i]) < len(intern_names) {
					wave_resolve_dotted(intern_names[words[i]], &ld_wave_pkgs, &ld_wave_seen_paths, &wave)
				}
			}
		} else if nd.kind == .Import_From {
			mod_name := intern_names[nd.a] if (nd.a != 0 && int(nd.a) < len(intern_names)) else ""
			base := wave_relative_target(pkg, int(nd.b), mod_name)
			if base != "" {
				wave_resolve_dotted(base, &ld_wave_pkgs, &ld_wave_seen_paths, &wave)
			}
		}
	}
	if len(wave) >= 2 {
		ld_run_prefetch_waves(&wave)
	}
}
