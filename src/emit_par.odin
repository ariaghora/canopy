package main

import "core:fmt"
import vmem "core:mem/virtual"
import "core:strconv"
import "core:strings"

// Parallel C emission for function bodies, function thunks, class method bodies, and class
// method thunks (`emf_bodies`, `emf_thunks`, `emc_bodies`, `emc_thunks`).
//
// Each work item emits into its own private buffer with local indices for shared global tables
// (`canopy_nm[]`, `canopy_sbox[]`, `canopy_aic[]`, `canopy_sic[]`, `canopy_cic[]`) wrapped in
// unambiguous sentinel markers `\x01<tag><local_idx>\x02` (raw 0x01 never appears in emitted C
// because all control bytes in C string literals are octal-escaped by `emf_c_lit`).
//
// After parallel emission completes:
//   1. The main thread assigns global table indices in strict deterministic item order
//      (exact first-seen order, byte-for-byte identical to sequential emission).
//   2. Workers patch placeholders into final global indices in parallel.
//   3. The main thread appends all chunks into `em_out` with a single capacity reservation.

@(thread_local) em_par_mode:      bool
@(thread_local) em_par_has_patch: bool

Em_Par_Kind :: enum u8 {
	Func_Body,
	Func_Thunk,
	Meth_Body,
	Meth_Thunk,
}

Em_Par_Item :: struct {
	kind: Em_Par_Kind,
	idx:  int, // ck_insts idx (Func_Body), ck_tmpls idx (Func_Thunk), cmethods idx (Meth_*)
}

Em_Par_Result :: struct {
	code:             []u8,
	has_patch:        bool,
	need_check_num:   bool,
	cast_used:        []u32,
	cached_order:     []u32,
	sbox_order:       []string,
	native_mods:      []string,
	mod_roots_owners: []int,
	aic_count:        int,
	sic_count:        int,
	cic_count:        int,
}

Em_Patch_Info :: struct {
	nm_map:   []int,
	sbox_map: []int,
	aic_base: int,
	sic_base: int,
	cic_base: int,
}

Em_Saved_State :: struct {
	out:              strings.Builder,
	ind:              int,
	tmp:              int,
	comp_iter:        bool,
	append_aug:       bool,
	append_target:    string,
	append_last:      string,
	ret:              Type_Id,
	cur_func:         u32,
	cur_func_leaf:    bool,
	ctx:              [dynamic]Em_Ctx,
	sig_volatile:     bool,
	vol_temps:        bool,
	cbody_ns_sym:     u32,
	range_loops:      [dynamic]Em_Range_Loop,
	gen:              Em_Gen,
	need_check_num:   bool,
	cast_used:        [dynamic]u32,
	cached_names:     map[u32]int,
	cached_order:     [dynamic]u32,
	aic_count:        int,
	sic_count:        int,
	cic_count:        int,
	sbox_map:         map[string]int,
	sbox_order:       [dynamic]string,
	native_mods:      map[string]bool,
	mod_roots_owners: map[int]struct{},
	par_mode:         bool,
	par_has_patch:    bool,
}

em_save_state :: proc() -> Em_Saved_State {
	return Em_Saved_State {
		out              = em_out,
		ind              = em_ind,
		tmp              = em_tmp,
		comp_iter        = em_comp_iter,
		append_aug       = em_append_aug,
		append_target    = em_append_target,
		append_last      = em_append_last,
		ret              = em_ret,
		cur_func         = em_cur_func,
		cur_func_leaf    = em_cur_func_leaf,
		ctx              = em_ctx,
		sig_volatile     = em_sig_volatile,
		vol_temps        = em_vol_temps,
		cbody_ns_sym     = em_cbody_ns_sym,
		range_loops      = em_range_loops,
		gen              = em_gen,
		need_check_num   = em_need_check_num,
		cast_used        = em_cast_used,
		cached_names     = em_cached_names,
		cached_order     = em_cached_order,
		aic_count        = em_aic_count,
		sic_count        = em_sic_count,
		cic_count        = em_cic_count,
		sbox_map         = em_sbox_map,
		sbox_order       = em_sbox_order,
		native_mods      = em_native_mods,
		mod_roots_owners = em_mod_roots_owners,
		par_mode         = em_par_mode,
		par_has_patch    = em_par_has_patch,
	}
}

em_restore_state :: proc(s: ^Em_Saved_State) {
	em_out = s.out
	em_ind = s.ind
	em_tmp = s.tmp
	em_comp_iter = s.comp_iter
	em_append_aug = s.append_aug
	em_append_target = s.append_target
	em_append_last = s.append_last
	em_ret = s.ret
	em_cur_func = s.cur_func
	em_cur_func_leaf = s.cur_func_leaf
	em_ctx = s.ctx
	em_sig_volatile = s.sig_volatile
	em_vol_temps = s.vol_temps
	em_cbody_ns_sym = s.cbody_ns_sym
	em_range_loops = s.range_loops
	em_gen = s.gen
	em_need_check_num = s.need_check_num
	em_cast_used = s.cast_used
	em_cached_names = s.cached_names
	em_cached_order = s.cached_order
	em_aic_count = s.aic_count
	em_sic_count = s.sic_count
	em_cic_count = s.cic_count
	em_sbox_map = s.sbox_map
	em_sbox_order = s.sbox_order
	em_native_mods = s.native_mods
	em_mod_roots_owners = s.mod_roots_owners
	em_par_mode = s.par_mode
	em_par_has_patch = s.par_has_patch
}

em_emit_one_func_thunk :: proc(ti: int) {
	tm := ck_tmpls[ti]
	inst := ck_insts[tm.dyn_inst]
	em_emit_thunk(inst.cname, inst.node, types[symbols[inst.sym].type], intern_get(tm.name))
}

em_emit_one_meth_thunk :: proc(m: u32) {
	cm := cmethods[m]
	label := fmt.tprintf("%s.%s", intern_get(classes[cm.cls].display_name), intern_get(cm.name))
	em_emit_thunk(emc_cnames[m], cm.node, types[symbols[cm.sym].type], label)
}

em_item_owner :: proc(item: Em_Par_Item) -> int {
	switch item.kind {
	case .Func_Body:
		return split_tag_owner(ck_insts[item.idx].cname)
	case .Func_Thunk:
		return split_tag_owner(ck_insts[ck_tmpls[item.idx].dyn_inst].cname)
	case .Meth_Body, .Meth_Thunk:
		return split_tag_owner(emc_cnames[item.idx])
	}
	return 0
}

Em_Par_Emit_Ctx :: struct {
	items:   []Em_Par_Item,
	results: []Em_Par_Result,
}

em_par_emit_worker :: proc(worker_id: int, start: int, end: int, user_data: rawptr) {
	_ = worker_id
	ctx := (^Em_Par_Emit_Ctx)(user_data)
	em_par_mode = true
	worker_out := strings.builder_make_len_cap(0, 16384, context.allocator)
	worker_cached_names := make(map[u32]int, 32, context.allocator)
	worker_sbox_map := make(map[string]int, 32, context.allocator)
	worker_native_mods := make(map[string]bool, 8, context.allocator)
	worker_mod_roots := make(map[int]struct{}, 8, context.allocator)
	for i in start ..< end {
		item := ctx.items[i]
		strings.builder_reset(&worker_out)
		clear(&worker_cached_names)
		clear(&worker_sbox_map)
		clear(&worker_native_mods)
		clear(&worker_mod_roots)
		em_out = worker_out
		em_ind = 0
		em_tmp = 0
		em_comp_iter = false
		em_append_aug = false
		em_append_target = ""
		em_append_last = ""
		em_ret = TY_INVALID
		em_cur_func = 0
		em_cur_func_leaf = false
		em_ctx = {}
		em_sig_volatile = false
		em_vol_temps = false
		em_cbody_ns_sym = 0
		em_range_loops = {}
		em_gen = {}
		em_need_check_num = false
		em_cast_used = {}
		em_cached_names = worker_cached_names
		em_cached_order = {}
		em_aic_count = 0
		em_sic_count = 0
		em_cic_count = 0
		em_sbox_map = worker_sbox_map
		em_sbox_order = {}
		em_native_mods = worker_native_mods
		em_mod_roots_owners = worker_mod_roots
		em_par_has_patch = false

		switch item.kind {
		case .Func_Body:
			inst := ck_insts[item.idx]
			em_function(inst.node, inst.cname)
		case .Func_Thunk:
			em_emit_one_func_thunk(item.idx)
		case .Meth_Body:
			m := u32(item.idx)
			em_function(cmethods[m].node, emc_cnames[m])
		case .Meth_Thunk:
			em_emit_one_meth_thunk(u32(item.idx))
		}
		worker_out = em_out
		worker_cached_names = em_cached_names
		worker_sbox_map = em_sbox_map
		worker_native_mods = em_native_mods
		worker_mod_roots = em_mod_roots_owners
		code_copy := make([]u8, len(em_out.buf), context.allocator)
		copy(code_copy, em_out.buf[:])

		res := Em_Par_Result {
			code           = code_copy,
			has_patch      = em_par_has_patch,
			need_check_num = em_need_check_num,
			cast_used      = em_cast_used[:],
			cached_order   = em_cached_order[:],
			sbox_order     = em_sbox_order[:],
			aic_count      = em_aic_count,
			sic_count      = em_sic_count,
			cic_count      = em_cic_count,
		}
		if len(em_native_mods) > 0 {
			nmods := make([]string, len(em_native_mods))
			k := 0
			for nm in em_native_mods {
				nmods[k] = nm
				k += 1
			}
			res.native_mods = nmods
		}
		if len(em_mod_roots_owners) > 0 {
			owners := make([]int, len(em_mod_roots_owners))
			k := 0
			for ow in em_mod_roots_owners {
				owners[k] = ow
				k += 1
			}
			res.mod_roots_owners = owners
		}
		ctx.results[i] = res
		free_all(context.temp_allocator)
	}
	em_par_mode = false
}

Em_Par_Patch_Ctx :: struct {
	results: []Em_Par_Result,
	patches: []Em_Patch_Info,
	patched: [][]u8,
}

em_par_patch_worker :: proc(worker_id: int, start: int, end: int, user_data: rawptr) {
	_ = worker_id
	ctx := (^Em_Par_Patch_Ctx)(user_data)
	num_buf: [32]u8
	for i in start ..< end {
		res := ctx.results[i]
		if !res.has_patch {
			ctx.patched[i] = res.code
			continue
		}
		p := ctx.patches[i]
		src := res.code
		out := make([dynamic]u8, 0, len(src) + 64, context.allocator)
		pos := 0
		n := len(src)
		for pos < n {
			// Scan fast for the 0x01 sentinel byte.
			seg_start := pos
			for pos < n && src[pos] != 1 {
				pos += 1
			}
			if pos > seg_start {
				append(&out, ..src[seg_start:pos])
			}
			if pos >= n {
				break
			}
			// Format: \x01<tag><digits>\x02
			tag := src[pos + 1]
			pos += 2
			val := 0
			for pos < n && src[pos] != 2 {
				val = val * 10 + int(src[pos] - '0')
				pos += 1
			}
			if pos < n && src[pos] == 2 {
				pos += 1
			}
			mapped := 0
			switch tag {
			case 'N':
				mapped = p.nm_map[val]
			case 'S':
				mapped = p.sbox_map[val]
			case 'A':
				mapped = p.aic_base + val
			case 'I':
				mapped = p.sic_base + val
			case 'C':
				mapped = p.cic_base + val
			}
			s := strconv.write_int(num_buf[:], i64(mapped), 10)
			append(&out, ..transmute([]u8)s)
		}
		ctx.patched[i] = out[:]
	}
}

// Emit all function bodies, function thunks, class method bodies, and class method thunks.
// Uses the parallel worker pool when there are enough items; falls back to direct sequential
// emission for small programs so single-file builds pay zero overhead.
em_emit_bodies_and_thunks :: proc(stmts: []u32) {
	items := make([dynamic]Em_Par_Item, 0, len(ck_insts) + len(cmethods))
	defer delete(items)
	for inst, ii in ck_insts {
		if inst.used {
			append(&items, Em_Par_Item{kind = .Func_Body, idx = ii})
		}
	}
	for tm, ti in ck_tmpls {
		if emf_needs_record(tm) {
			inst := ck_insts[tm.dyn_inst]
			if em_direct_call_kind(inst.node, types[symbols[inst.sym].type]) == 0 {
				append(&items, Em_Par_Item{kind = .Func_Thunk, idx = ti})
			}
		}
	}
	for ci in classes {
		for m in ci.methods {
			if cmethods[m].live {
				append(&items, Em_Par_Item{kind = .Meth_Body, idx = int(m)})
			}
		}
	}
	for ci in classes {
		for m in ci.methods {
			if cmethods[m].needs_slot && em_direct_call_kind(cmethods[m].node, types[symbols[cmethods[m].sym].type]) == 0 {
				append(&items, Em_Par_Item{kind = .Meth_Thunk, idx = int(m)})
			}
		}
	}

	// Place imported-module items before main-module (owner 0) items so that editing the main
	// file (adding strings, attributes, or calls) never shifts global canopy_sbox / canopy_nm /
	// IC indices of cached imported modules.
	if source_is_combined && len(items) > 1 {
		ordered := make([dynamic]Em_Par_Item, 0, len(items))
		for item in items {
			if em_item_owner(item) != 0 {
				append(&ordered, item)
			}
		}
		for item in items {
			if em_item_owner(item) == 0 {
				append(&ordered, item)
			}
		}
		delete(items)
		items = ordered
	}

	if len(items) < 32 || par_worker_count() <= 1 {
		_ = stmts
		for item in items {
			switch item.kind {
			case .Func_Body:
				inst := ck_insts[item.idx]
				em_progress_done += 1
				if progress_stage_due() {
					progress_stage_update("%d/%d functions", em_progress_done, em_progress_total)
				}
				em_function(inst.node, inst.cname)
			case .Func_Thunk:
				em_emit_one_func_thunk(item.idx)
			case .Meth_Body:
				m := u32(item.idx)
				em_progress_done += 1
				if progress_stage_due() {
					progress_stage_update("%d/%d functions", em_progress_done, em_progress_total)
				}
				em_function(cmethods[m].node, emc_cnames[m])
			case .Meth_Thunk:
				em_emit_one_meth_thunk(u32(item.idx))
			}
			free_all(context.temp_allocator)
		}
		return
	}

	if progress_mode != .Off {
		progress_stage_update("emitting %d functions and thunks", len(items))
	}

	results := make([]Em_Par_Result, len(items), context.temp_allocator)
	saved := em_save_state()
	emit_ctx := Em_Par_Emit_Ctx {
		items   = items[:],
		results = results,
	}
	par_for(len(items), 32, 8, .Stage, &emit_ctx, em_par_emit_worker)
	em_restore_state(&saved)

	// Deterministic global table assignment in exact sequential item order.
	cast_seen := make(map[u32]struct{}, len(em_cast_used) + 16, context.temp_allocator)
	for cid in em_cast_used {
		cast_seen[cid] = {}
	}
	patches := make([]Em_Patch_Info, len(items), context.temp_allocator)
	c_alloc := vmem.arena_allocator(&c_arena)
	for &res, i in results {
		if res.need_check_num {
			em_need_check_num = true
		}
		for cid in res.cast_used {
			if cid not_in cast_seen {
				cast_seen[cid] = {}
				append(&em_cast_used, cid)
			}
		}
		for nm in res.native_mods {
			em_native_mods[nm] = true
		}
		for ow in res.mod_roots_owners {
			em_mod_roots_owners[ow] = {}
		}

		p := Em_Patch_Info {
			aic_base = em_aic_count,
			sic_base = em_sic_count,
			cic_base = em_cic_count,
		}
		em_aic_count += res.aic_count
		em_sic_count += res.sic_count
		em_cic_count += res.cic_count

		if len(res.cached_order) > 0 {
			nmap := make([]int, len(res.cached_order), context.temp_allocator)
			for id, li in res.cached_order {
				gidx, ok := em_cached_names[id]
				if !ok {
					gidx = len(em_cached_order)
					em_cached_names[id] = gidx
					append(&em_cached_order, id)
				}
				nmap[li] = gidx
			}
			p.nm_map = nmap
		}
		if len(res.sbox_order) > 0 {
			smap := make([]int, len(res.sbox_order), context.temp_allocator)
			for lit, li in res.sbox_order {
				gidx, ok := em_sbox_map[lit]
				if !ok {
					owned := strings.clone(lit, c_alloc)
					gidx = len(em_sbox_order)
					em_sbox_map[owned] = gidx
					append(&em_sbox_order, owned)
				}
				smap[li] = gidx
			}
			p.sbox_map = smap
		}
		patches[i] = p
	}

	// Parallel placeholder patching.
	patched := make([][]u8, len(items), context.temp_allocator)
	patch_ctx := Em_Par_Patch_Ctx {
		results = results,
		patches = patches,
		patched = patched,
	}
	par_for(len(items), 32, 16, .Stage, &patch_ctx, em_par_patch_worker)

	// Single reservation + fast linear append into global `em_out`.
	total_bytes := 0
	for chunk in patched {
		total_bytes += len(chunk)
	}
	reserve(&em_out.buf, len(em_out.buf) + total_bytes)
	for chunk in patched {
		if len(chunk) > 0 {
			append(&em_out.buf, ..chunk)
		}
	}

	par_reset_stage()
	free_all(context.temp_allocator)
}
