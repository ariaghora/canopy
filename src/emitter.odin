package main

import "core:fmt"
import vmem "core:mem/virtual"
import "core:slice"
import "core:strconv"
import "core:strings"

// Stage 4. Typed AST to one C file. See docs/DESIGN.md "Names in the generated C",
// "Semantic rules" and "Runtime API". The returned text lives in `c_arena`.
//
// Every expression is lowered to three-address statements: each non-atomic operand
// becomes a temp `t<N>` declared where it is computed, so C sees one operation per
// statement and Python's left-to-right order (and error/print order) is kept. An atom
// is a literal, a `py_` name or a temp. `and`/`or`, `if` expressions and chained
// comparisons become `if` statements around the code of the operands that may be
// skipped. Scratch strings live in context.temp_allocator, freed after each C function
// (and after each module-level statement).

@(thread_local) em_out: strings.Builder
@(thread_local) em_ind: int
@(thread_local) em_tmp: int // temp counter of the C function being emitted
@(thread_local) em_comp_iter: bool // opening the loop of a comprehension clause: CPython evaluates a set display there as an ordinary display (not as a frozenset constant)
@(thread_local) em_append_aug: bool // lowering `x += v`: a `+` of strings or Values grows its left operand in place (rt_str_append / rt_val_append)
@(thread_local) em_append_target: string // C name of x while the value of `x = x + a + ...` is lowered, else ""
@(thread_local) em_append_last: string // the temp that holds the result of the last append of that chain, the left operand of the next `+`
@(thread_local) em_ret: Type_Id // return type of the C function being emitted
@(thread_local) em_cur_func: u32 // Func_Def node currently being emitted (0 at module level)
@(thread_local) em_cur_func_leaf: bool // true when em_cur_func is a provably non-recursive leaf (rt_enter/rt_leave elided)
@(thread_local) em_ctx: [dynamic]Em_Ctx // the loops and `try` regions around the statement being emitted, innermost last
@(thread_local) em_sig_volatile: bool // em_signature declares the parameters volatile (the function has a `try`, so it calls setjmp)
@(thread_local) em_vol_temps: bool // the temporaries of the code being emitted are volatile too (a function or `main` with a `try`): GCC's -Wclobbered reports every non-volatile local that is live across setjmp

// Set when a Value is stored into a number slot that allows only some tags: the prelude then defines em_check_num.
@(thread_local) em_need_check_num: bool
@(thread_local) em_cast_used: [dynamic]u32 // the classes whose cls_<C>_cast helper the code calls: emit_c defines exactly those (an unused static function is a -Wunused-function error under clang)
@(thread_local) em_cached_names: map[u32]int // interned attr name id -> index in canopy_nm[]
@(thread_local) em_cached_order: [dynamic]u32 // deterministic emission order of cached attr name slots
@(thread_local) em_aic_count: int // per-callsite attribute-load inline cache count (canopy_aic[])
@(thread_local) em_sic_count: int // per-callsite attribute-store inline cache count (canopy_sic[])
@(thread_local) em_cic_count: int // per-callsite method-call inline cache count (canopy_cic[])
@(thread_local) em_sbox_map: map[string]int // C literal body (inside RT_STR(...)) -> index in canopy_sbox[]
@(thread_local) em_sbox_order: [dynamic]string // deterministic emission order of canopy_sbox[] literals
@(thread_local) em_native_mods: map[string]bool // native core modules referenced by this program; main() registers only these
@(thread_local) em_mod_roots_owners: map[int]struct{} // module owners whose canopy_m<T>_roots is defined
em_id_aiter: u32
em_id_anext: u32
em_use_mod_frames: bool // program calls sys._getframe / sys._getframemodulename: track active module name per call frame
em_progress_done: int
em_progress_total: int
em_cls_live: []bool // post-prune live static classes (classes[cid])
em_sym_live: []bool // post-prune live Global symbols (symbols[gid])
em_stmt_skip: map[u32]bool // post-prune dead top-level pure-constant placeholder Assign statements
em_live_mods: map[int]bool // post-prune Python modules with surviving code/data/references
em_sys_mod_live: map[int]bool // post-prune non-dyn Python modules live in sys.modules
em_rt_units_extra: map[string]bool // extra on-demand RT_UNITS required directly by emitted C (e.g. map/filter/input)
em_post_native_mods: map[string]bool // post-prune native core modules referenced by surviving code
em_has_globals_call: bool // post-prune surviving globals()[...] access
em_mod_obj_used: bool // post-prune surviving __canopy_mkmod / ATTR_MOD_GLOBAL reference

em_emit_mod_dirty :: proc(owner: int, val_expr := "", val_type := TY_INVALID) {
	em_mod_roots_owners[owner] = {}
	tag := ld_tag(owner)
	if val_expr != "" && val_type != TY_INVALID {
		ct := em_c_type(val_type)
		if ct == "rt_val" || ct == "rt_num" {
			em_ln(fmt.tprintf("rt_gc_mod_dirty_val(&canopy_m%d_roots, %s);", tag, val_expr))
			return
		}
		if ct == "rt_pint" {
			em_ln(fmt.tprintf("if (%s.big) rt_gc_mod_dirty(&canopy_m%d_roots);", val_expr, tag))
			return
		}
	}
	em_ln(fmt.tprintf("rt_gc_mod_dirty(&canopy_m%d_roots);", tag))
}

em_use_native_mod :: proc(name: string) {
	em_native_mods[name] = true
	if name == "annotationlib" || name == "_typing" {
		em_native_mods["_eval"] = true
	}
}

EM_CHECK_NUM_HELPER :: `/* a Value stored into a number slot: it must be a number whose tag the slot allows (mask bits as NUM_INT 1, NUM_FLOAT 2, NUM_BOOL 4) */
static rt_num em_check_num(rt_val v, unsigned mask) {
    rt_num n = rt_val_as_num(v);
    uint8_t tg = rt_val_tag(n);
    if (((1u << (tg == RT_T_BIG ? 0u : (unsigned)tg)) & mask) == 0) {
        rt_fail("TypeError", "a number of another type than the annotation allows");
    }
    return n;
}

`

em_post_mark_native :: proc(name: string) {
	em_post_native_mods[name] = true
	if name == "annotationlib" || name == "_typing" {
		em_post_native_mods["_eval"] = true
	}
}

em_post_mark_type :: proc(t: Type_Id) {
	if t == TY_INVALID || int(t) >= len(types) {
		return
	}
	#partial switch types[t].kind {
	case .Instance, .Class_Obj:
		cid := int(types[t].a)
		if cid >= 0 && cid < len(em_cls_live) {
			em_cls_live[cid] = true
		}
	}
}

em_post_mark_isinstance_classes :: proc(t: u32) {
	if t == 0 {
		return
	}
	nd := nodes[t]
	if nd.kind == .Binary && nd.op == .Bit_Or {
		em_post_mark_isinstance_classes(nd.a)
		em_post_mark_isinstance_classes(nd.b)
		return
	}
	members := []u32{t}
	if nd.kind == .Tuple_Display {
		members = list_get(nd.a)
	}
	for m in members {
		if nodes[m].c > 0 {
			cid := int(nodes[m].c - 1)
			if cid >= 0 && cid < len(em_cls_live) {
				em_cls_live[cid] = true
			}
		}
	}
}

em_post_is_pure_const_lit :: proc(i: u32) -> bool {
	if i == 0 || .Rt_Error in nodes[i].flags {
		return false
	}
	#partial switch nodes[i].kind {
	case .None_Lit, .Bool_Lit, .Float_Lit, .Str_Lit, .Ellipsis_Lit:
		return true
	case .Int_Lit:
		return !(.Big_Lit in nodes[i].flags)
	}
	return false
}

em_post_is_dead_placeholder_assign :: proc(s: u32) -> (gsym: u32, ok: bool) {
	n := nodes[s]
	if n.kind != .Assign || n.c != 0 || emf_flagged(s) || emf_flagged(n.a) || emf_flagged(n.b) {
		return 0, false
	}
	tn := nodes[n.a]
	if tn.kind != .Name || tn.b == 0 || tn.a == u32(Name_Id.Dunder_Name) {
		return 0, false
	}
	sym := symbols[tn.b]
	if sym.kind != .Global {
		return 0, false
	}
	if !em_post_is_pure_const_lit(n.b) {
		return 0, false
	}
	vt := nodes[n.b].type
	nt := em_name_type(n.a)
	if vt == TY_INVALID || nt == TY_INVALID {
		return 0, false
	}
	tk := types[nt].kind
	vk := types[vt].kind
	if tk != vk && tk != .Value && tk != .Num {
		return 0, false
	}
	return tn.b, true
}

em_post_tmpl_has_name_default :: proc(tm: Func_Template) -> bool {
	if !emf_needs_record(tm) {
		return false
	}
	inst := ck_insts[tm.dyn_inst]
	params := list_get(nodes[inst.node].b)
	npos := param_npos(params)
	first := npos - emf_param_defaults(inst.node)
	for k in first ..< npos {
		_, def := param_split(params[3 * k + 1])
		if nodes[def].kind == .Name {
			return true
		}
	}
	return false
}

em_post_stmt_is_noop :: proc(s: u32) -> bool {
	if pr_skip_stmts[s] || em_stmt_skip[s] {
		return true
	}
	n := nodes[s]
	#partial switch n.kind {
	case .Pass, .Import, .Import_From:
		return true
	case .Expr_Stmt:
		if !emf_flagged(s) {
			#partial switch nodes[n.a].kind {
			case .Str_Lit, .Int_Lit, .Float_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit:
				return true
			}
		}
	case .Func_Def:
		if len(ck_insts) == 0 {
			return true
		}
		t := emf_tmpl_of_def(s)
		if t < 0 || !emf_needs_record(ck_tmpls[t]) {
			return true
		}
		if !ck_tmpls[t].slot && !em_post_tmpl_has_name_default(ck_tmpls[t]) {
			return true
		}
	case .Class_Def:
		cid := int(n.c)
		if cid < 0 || cid >= len(em_cls_live) || !em_cls_live[cid] {
			return true
		}
		ci := classes[cid]
		has_slot := false
		for m in ci.methods {
			if cmethods[m].needs_slot {
				has_slot = true
				break
			}
		}
		reg_glob := (symbols[ci.sym].glob & GLOB_READ != 0) && (em_has_globals_call || em_post_native_mods["_eval"])
		if !ci.dyn && !has_slot && !reg_glob {
			return true
		}
	}
	return false
}

Em_Post_Ctx :: struct {
	gf_id:       u32,
	gfm_id:      u32,
	cls_of_sym:  map[u32]int,
	mod_by_name: map[string]int,
	dir0_mods:   map[int]bool,
	in_func:     bool,
}

em_post_scan_node :: proc(ctx: ^Em_Post_Ctx, id: u32) {
	if id == 0 || int(id) >= len(nodes) || pr_skip_stmts[id] {
		return
	}
	n := nodes[id]
	em_post_mark_type(n.type)
	#partial switch n.kind {
	case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit, .Pass, .Break, .Continue, .Import, .Import_From:
		return
	case .Name:
		if n.a == ctx.gf_id || n.a == ctx.gfm_id {
			em_use_mod_frames = true
		}
		if n.d == ATTR_NATIVE && n.b == 0 {
			mod_name := intern_get(n.c)
			em_post_mark_native(mod_name)
			if mod_name == "sys" || mod_name == "builtins" {
				em_post_mark_native("_io")
			}
			if mod_name == "builtins" {
				em_post_mark_native("_eval")
			}
			return
		}
		if n.d == ATTR_MOD_GLOBAL && n.b == 0 {
			em_mod_obj_used = true
			if mi, ok := ctx.mod_by_name[intern_get(n.c)]; ok {
				em_live_mods[mi] = true
			}
			return
		}
		if n.b != 0 && int(n.b) < len(symbols) {
			sym := symbols[n.b]
			em_post_mark_type(sym.type)
			#partial switch sym.kind {
			case .Global:
				em_sym_live[n.b] = true
			case .Class:
				if cid, ok := ctx.cls_of_sym[n.b]; ok {
					em_cls_live[cid] = true
				}
			case .Builtin:
				#partial switch sym.builtin {
				case .Open:
					em_post_mark_native("_io")
				case .Eval, .Exec, .Compile, .Dunder_Import:
					em_post_mark_native("_eval")
				case .Misc_Fn:
					if intern_get(n.a) == "input" {
						em_rt_units_extra["rt_core_builtins"] = true
					}
				case:
					tcn := ck_type_class_name(n.a)
					if tcn == "map" || tcn == "filter" {
						em_rt_units_extra["rt_core_itertools"] = true
					}
				}
			}
		}
	case .Unary, .Starred, .Expr_Stmt, .Return:
		em_post_scan_node(ctx, n.a)
	case .Binary, .Bool_Op, .Walrus:
		em_post_scan_node(ctx, n.a)
		em_post_scan_node(ctx, n.b)
	case .If_Exp, .Slice:
		em_post_scan_node(ctx, n.a)
		em_post_scan_node(ctx, n.b)
		em_post_scan_node(ctx, n.c)
	case .Compare:
		em_post_scan_node(ctx, n.a)
		pairs := list_get(n.b)
		for k := 1; k < len(pairs); k += 2 {
			em_post_scan_node(ctx, pairs[k])
		}
	case .Attribute:
		if n.b == ctx.gf_id || n.b == ctx.gfm_id {
			em_use_mod_frames = true
		}
		switch n.d {
		case ATTR_NATIVE:
			mod_name := intern_get(n.c)
			attr_name := intern_get(n.b)
			em_post_mark_native(mod_name)
			if (mod_name == "sys" && (attr_name == "stdin" || attr_name == "stdout" || attr_name == "stderr")) ||
				(mod_name == "builtins" && attr_name == "open") {
				em_post_mark_native("_io")
			}
			if mod_name == "builtins" && (attr_name == "eval" || attr_name == "exec" || attr_name == "compile") {
				em_post_mark_native("_eval")
			}
		case ATTR_FIELD:
			em_post_scan_node(ctx, n.a)
			if n.a != 0 && nodes[n.a].type != TY_INVALID && types[nodes[n.a].type].kind == .Instance {
				cid := int(types[nodes[n.a].type].a)
				if cid >= 0 && cid < len(em_cls_live) {
					em_cls_live[cid] = true
				}
			}
		case ATTR_CLASS_ATTR, ATTR_CLASS_SLOT:
			cid := int(n.c)
			if cid >= 0 && cid < len(em_cls_live) {
				em_cls_live[cid] = true
			}
		case ATTR_SUPER:
			em_post_scan_node(ctx, n.a)
			if n.a != 0 && nodes[n.a].c != 0 {
				cid := int(n.c)
				if cid >= 0 && cid < len(em_cls_live) {
					em_cls_live[cid] = true
				}
			}
		case:
			em_post_scan_node(ctx, n.a)
		}
	case .Subscript:
		if n.c == GLOBALS_ACCESS {
			em_has_globals_call = true
		}
		em_post_scan_node(ctx, n.a)
		em_post_scan_node(ctx, n.b)
	case .Call:
		if n.builtin == .None {
			#partial switch Method(n.d) {
			case .Construct, .Construct_Dyn:
				cid := int(n.e)
				if cid >= 0 && cid < len(em_cls_live) {
					em_cls_live[cid] = true
				}
			case .User_Direct:
				if n.e > 0 && int(n.e) < len(cmethods) {
					cid := int(cmethods[n.e].cls)
					if cid >= 0 && cid < len(em_cls_live) {
						em_cls_live[cid] = true
					}
				}
			case .Super_Call:
				if n.a != 0 && nodes[n.a].a != 0 && nodes[nodes[n.a].a].c != 0 {
					cid := int(n.e)
					if cid >= 0 && cid < len(em_cls_live) {
						em_cls_live[cid] = true
					}
				}
			}
			em_post_scan_node(ctx, n.a)
		} else {
			#partial switch n.builtin {
			case .Open:
				em_post_mark_native("_io")
			case .Eval, .Exec, .Compile, .Dunder_Import:
				em_post_mark_native("_eval")
			case .Globals:
				em_has_globals_call = true
			case .Map, .Filter:
				em_rt_units_extra["rt_core_itertools"] = true
			case .Misc_Fn:
				if n.a != 0 && nodes[n.a].kind == .Name {
					mname := intern_get(nodes[n.a].a)
					if mname == "input" {
						em_rt_units_extra["rt_core_builtins"] = true
					} else if mname == "dir" && len(list_get(n.b)) == 0 && !ctx.in_func {
						mi, _ := ld_module_of_pos(n.pos)
						ctx.dir0_mods[mi] = true
					}
				}
			case .Isinstance:
				args := list_get(n.b)
				if n.d & ISA_CLASS != 0 && len(args) >= 2 {
					em_post_mark_isinstance_classes(args[1])
				}
			case .Mod_New:
				em_mod_obj_used = true
				args := list_get(n.b)
				if len(args) >= 1 && nodes[args[0]].kind == .Str_Lit {
					if mi, ok := ctx.mod_by_name[intern_get(nodes[args[0]].a)]; ok {
						em_live_mods[mi] = true
					}
				}
			}
		}
		for arg in list_get(n.b) {
			em_post_scan_node(ctx, arg)
		}
		kws := list_get(n.c)
		for k := 0; k + 1 < len(kws); k += 2 {
			em_post_scan_node(ctx, kws[k + 1])
		}
	case .List_Display, .Tuple_Display, .Set_Display:
		for item in list_get(n.a) {
			em_post_scan_node(ctx, item)
		}
	case .Dict_Display:
		words := list_get(n.a)
		for k := 0; k + 1 < len(words); k += 2 {
			if !is_dict_unpack_key(words[k]) {
				em_post_scan_node(ctx, words[k])
			}
			em_post_scan_node(ctx, words[k + 1])
		}
	case .List_Comp, .Gen_Exp:
		em_post_scan_node(ctx, n.a)
		for cl in list_get(n.b) {
			cn := nodes[cl]
			em_post_scan_node(ctx, cn.a)
			em_post_scan_node(ctx, cn.b)
			for flt in list_get(cn.c) {
				em_post_scan_node(ctx, flt)
			}
		}
	case .Super:
		if n.c != 0 {
			cid := int(n.c - 1)
			if cid >= 0 && cid < len(em_cls_live) {
				em_cls_live[cid] = true
			}
		} else {
			em_post_scan_node(ctx, n.a)
		}
		em_post_scan_node(ctx, n.b)
	case .Lambda:
		// Lambda body is scanned via ck_insts[k].used
	case .Assign:
		em_post_scan_node(ctx, n.a)
		em_post_scan_node(ctx, n.b)
		for t in list_get(n.c) {
			em_post_scan_node(ctx, t)
		}
	case .Ann_Assign:
		if n.c != 0 {
			em_post_scan_node(ctx, n.a)
			em_post_scan_node(ctx, n.c)
		}
	case .Aug_Assign:
		em_post_scan_node(ctx, n.a)
		em_post_scan_node(ctx, n.b)
	case .Del:
		for t in list_get(n.a) {
			em_post_scan_node(ctx, t)
		}
	case .Assert:
		em_post_scan_node(ctx, n.a)
		em_post_scan_node(ctx, n.b)
	case .Raise:
		em_post_scan_node(ctx, n.a)
		em_post_scan_node(ctx, n.b)
	case .If:
		em_post_scan_node(ctx, n.a)
		for s in list_get(n.b) {
			em_post_scan_node(ctx, s)
		}
		for s in list_get(n.c) {
			em_post_scan_node(ctx, s)
		}
	case .While:
		em_post_scan_node(ctx, n.a)
		for s in list_get(n.b) {
			em_post_scan_node(ctx, s)
		}
		for s in list_get(n.c) {
			em_post_scan_node(ctx, s)
		}
	case .For:
		em_post_scan_node(ctx, n.a)
		em_post_scan_node(ctx, n.b)
		for s in list_get(n.c) {
			em_post_scan_node(ctx, s)
		}
		for s in list_get(n.d) {
			em_post_scan_node(ctx, s)
		}
	case .Try:
		for s in list_get(n.a) {
			em_post_scan_node(ctx, s)
		}
		for h in list_get(n.b) {
			hn := nodes[h]
			em_post_scan_node(ctx, hn.a)
			for s in list_get(hn.c) {
				em_post_scan_node(ctx, s)
			}
		}
		for s in list_get(n.c) {
			em_post_scan_node(ctx, s)
		}
		for s in list_get(n.d) {
			em_post_scan_node(ctx, s)
		}
	}
}

em_post_scan_func_defaults :: proc(ctx: ^Em_Post_Ctx, fn: u32) {
	params := list_get(nodes[fn].b)
	count := len(params) / 3
	for k in 0 ..< count {
		_, def := param_split(params[3 * k + 1])
		if def != 0 {
			em_post_scan_node(ctx, def)
		}
	}
}

em_post_prune_analyze :: proc(stmts: []u32) {
	em_cls_live = make([]bool, len(classes), vmem.arena_allocator(&c_arena))
	em_sym_live = make([]bool, len(symbols), vmem.arena_allocator(&c_arena))
	clear(&em_stmt_skip)
	clear(&em_live_mods)
	clear(&em_sys_mod_live)
	clear(&em_rt_units_extra)
	clear(&em_post_native_mods)
	em_has_globals_call = false
	em_mod_obj_used = false
	em_use_mod_frames = false

	ctx := Em_Post_Ctx {
		gf_id       = intern("_getframe"),
		gfm_id      = intern("_getframemodulename"),
		cls_of_sym  = make(map[u32]int, len(classes), context.temp_allocator),
		mod_by_name = make(map[string]int, len(ld_modules), context.temp_allocator),
		dir0_mods   = make(map[int]bool, 4, context.temp_allocator),
	}
	for ci, cid in classes {
		ctx.cls_of_sym[ci.sym] = cid
	}
	for mi in 1 ..< len(ld_modules) {
		mn := ld_modules[mi].shown_name if ld_modules[mi].shown_name != "" else ld_modules[mi].name_text
		if mn != "" {
			ctx.mod_by_name[mn] = mi
		}
		if ld_modules[mi].name_text != "" {
			ctx.mod_by_name[ld_modules[mi].name_text] = mi
		}
	}

	// 1. Scan surviving function instances, their signatures/locals/defaults, and surviving templates.
	live_func_nodes := make(map[u32]bool, len(ck_insts) + len(cmethods), context.temp_allocator)
	ctx.in_func = true
	for inst in ck_insts {
		if !inst.used {
			continue
		}
		live_func_nodes[inst.node] = true
		ft := types[nodes[inst.node].type]
		em_post_mark_type(ft.a)
		for pt in list_get(ft.b) {
			em_post_mark_type(pt)
		}
		if locals, ok := em_func_locals[inst.node]; ok {
			for lid in locals {
				em_post_mark_type(symbols[lid].type)
			}
		}
		em_post_scan_func_defaults(&ctx, inst.node)
		for s in list_get(nodes[inst.node].c) {
			em_post_scan_node(&ctx, s)
		}
	}
	for tm in ck_tmpls {
		if !emf_needs_record(tm) {
			continue
		}
		if tm.slot && tm.slot_sym != 0 {
			em_sym_live[tm.slot_sym] = true
		}
		em_post_scan_func_defaults(&ctx, ck_insts[tm.dyn_inst].node)
	}

	// 2. Scan surviving static class methods and mark their owning classes live.
	for ci, cid in classes {
		for m in ci.methods {
			cm := cmethods[m]
			if !cm.live && !cm.needs_slot {
				continue
			}
			em_cls_live[cid] = true
			if cm.live {
				live_func_nodes[cm.node] = true
				ft := types[nodes[cm.node].type]
				em_post_mark_type(ft.a)
				for pt in list_get(ft.b) {
					em_post_mark_type(pt)
				}
				if locals, ok := em_func_locals[cm.node]; ok {
					for lid in locals {
						em_post_mark_type(symbols[lid].type)
					}
				}
				for s in list_get(nodes[cm.node].c) {
					em_post_scan_node(&ctx, s)
				}
			}
			if cm.needs_slot {
				em_post_scan_func_defaults(&ctx, cm.node)
			}
		}
	}

	// 3. Scan surviving top-level statements, deferring pure-constant placeholder assigns to dead globals.
	ctx.in_func = false
	Deferred_Assign :: struct {
		stmt: u32,
		gsym: u32,
	}
	deferred := make([dynamic]Deferred_Assign, 0, 128, context.temp_allocator)
	for s in stmts {
		if pr_skip_stmts[s] {
			continue
		}
		n := nodes[s]
		#partial switch n.kind {
		case .Pass, .Import, .Import_From, .Func_Def, .Class_Def:
			continue
		case .Expr_Stmt:
			if !emf_flagged(s) {
				#partial switch nodes[n.a].kind {
				case .Str_Lit, .Int_Lit, .Float_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit:
					continue
				}
			}
		}
		if gsym, is_ph := em_post_is_dead_placeholder_assign(s); is_ph {
			append(&deferred, Deferred_Assign{stmt = s, gsym = gsym})
			continue
		}
		em_post_scan_node(&ctx, s)
	}

	// 4. Mark globals/classes exposed to surviving globals() / eval() / 0-arg dir().
	if em_has_globals_call || em_post_native_mods["_eval"] {
		for gsym, gid in symbols {
			if gsym.kind == .Global && gsym.glob != 0 && types[gsym.type].kind == .Value {
				em_sym_live[gid] = true
			}
		}
		for ci, cid in classes {
			if symbols[ci.sym].glob & GLOB_READ != 0 {
				em_cls_live[cid] = true
			}
		}
	}
	if len(ctx.dir0_mods) > 0 {
		for gsym, gid in symbols {
			if gsym.kind != .Global {
				continue
			}
			owner := split_tag_owner(fmt.tprintf("py_%s", intern_get(gsym.name)))
			if ctx.dir0_mods[owner] {
				em_sym_live[gid] = true
			}
		}
	}

	// 5. Propagate live static classes to all base classes and record live native base modules.
	for {
		changed := false
		for cid in 0 ..< len(classes) {
			if !em_cls_live[cid] {
				continue
			}
			for b in classes[cid].bases {
				if b.cid >= 0 && b.cid < len(classes) && !em_cls_live[b.cid] {
					em_cls_live[b.cid] = true
					changed = true
				}
			}
		}
		if !changed {
			break
		}
	}
	for cid in 0 ..< len(classes) {
		if !em_cls_live[cid] {
			continue
		}
		for b in classes[cid].bases {
			if b.native {
				for nb in NATIVE_BASES {
					if intern(nb.c_class) == b.name {
						em_post_mark_native(nb.module)
					}
				}
			}
		}
	}

	// 6. Finalize skipped pure-constant placeholder assigns whose target global is completely dead.
	for d in deferred {
		if !em_sym_live[d.gsym] {
			em_stmt_skip[d.stmt] = true
		}
	}

	// 7. Recompute post-prune live Python modules and sys.modules reachability.
	em_live_mods[0] = true
	dyn_init_live := make(map[int]bool, len(ld_modules), context.temp_allocator)
	for inst in ck_insts {
		if !inst.used {
			continue
		}
		em_live_mods[split_tag_owner(inst.cname)] = true
	}
	for mi in 1 ..< len(ld_modules) {
		if ld_modules[mi].dyn && ld_modules[mi].dyn_name != 0 {
			for inst in ck_insts {
				if inst.used && nodes[inst.node].a == ld_modules[mi].dyn_name && len(list_get(nodes[inst.node].b)) == 0 && types[types[nodes[inst.node].type].a].kind == .None {
					dyn_init_live[mi] = true
					em_live_mods[mi] = true
					break
				}
			}
		}
	}
	for cid in 0 ..< len(classes) {
		if em_cls_live[cid] {
			em_live_mods[split_tag_owner(fmt.tprintf("cls_%s_desc", intern_get(classes[cid].name)))] = true
		}
	}
	for gsym, gid in symbols {
		if gsym.kind == .Global && em_sym_live[gid] {
			em_live_mods[split_tag_owner(fmt.tprintf("py_%s", intern_get(gsym.name)))] = true
		}
	}
	for s in stmts {
		if !em_post_stmt_is_noop(s) {
			em_live_mods[em_stmt_owner(s)] = true
		}
	}
	for mi in em_live_mods {
		em_sys_mod_live[mi] = true
	}
	for {
		changed := false
		for mi in 0 ..< len(ld_modules) {
			if !em_sys_mod_live[mi] {
				continue
			}
			if mi > 0 {
				p := ld_modules[mi].parent
				if p > 0 && p < len(ld_modules) && !ld_modules[p].dyn && !em_sys_mod_live[p] {
					em_sys_mod_live[p] = true
					changed = true
				}
			}
			for stmt in ld_modules[mi].sites {
				site := ld_sites[stmt]
				if site == nil {
					continue
				}
				site_live := (site.func == 0 && (mi == 0 || !ld_modules[mi].dyn || dyn_init_live[mi])) || live_func_nodes[site.func]
				if !site_live {
					continue
				}
				for target in site.chain {
					if target > 0 && target < len(ld_modules) && !ld_modules[target].dyn && !em_sys_mod_live[target] {
						em_sys_mod_live[target] = true
						changed = true
					}
				}
			}
		}
		if !changed {
			break
		}
	}

	// Keep native_thread_used in sync with post-prune live native cores (used by em_is_leaf_node).
	native_thread_used = em_post_native_mods["_thread"]
	free_all(context.temp_allocator)
}

emit_c :: proc() -> string {
	strings.builder_init(&em_out, vmem.arena_allocator(&c_arena))
	em_ind = 0
	em_tmp = 0
	em_need_check_num = false
	clear(&em_cast_used)
	clear(&em_cached_names)
	clear(&em_cached_order)
	em_aic_count = 0
	em_sic_count = 0
	em_cic_count = 0
	clear(&em_sbox_map)
	clear(&em_sbox_order)
	clear(&em_native_mods)
	clear(&em_mod_roots_owners)
	clear(&em_dflt_links)
	stmts := list_get(nodes[module_root].a)
	emf_index_tmpls()
	prune_program()
	emf_prepare()
	emc_prepare()
	em_post_prune_analyze(stmts)
	ir_analyze(stmts)

	if !em_post_native_mods["_thread"] && !em_post_native_mods["_eval"] {
		em_ln("#define RT_SINGLE_THREADED 1")
	}
	em_ln("#include \"rt.h\"")
	em_ln("#include <math.h>")
	// Python recursion without a base case is a RecursionError at run time (rt_enter), not a build error.
	em_ln("#pragma GCC diagnostic ignored \"-Winfinite-recursion\"") // standard C ignores a pragma it does not know; clang and GCC 12 or later honour this spelling
	em_ln()
	helper_at := len(em_out.buf) // the optional helper functions are inserted here once the bodies are known
	emc_decls()
	casts_at := len(em_out.buf) // the definitions of the cast helpers that are used are inserted here
	emf_prototypes(stmts)
	emc_prototypes()
	em_ln()
	for gsym, gid in symbols {
		if gsym.kind == .Global && em_sym_live[gid] {
			em_ln(em_cdecl(em_c_type(gsym.type), fmt.tprintf("py_%s", intern_get(gsym.name))), ";")
			if gsym.needs_set_flag {
				em_ln("rt_bool ", em_flag_name(u32(gid)), ";")
			}
		}
	}
	em_ln()
	emf_decls()
	em_ln()
	em_progress_done = 0
	em_progress_total = 0
	if progress_mode != .Off {
		for inst in ck_insts {
			if inst.used {
				em_progress_total += 1
			}
		}
		for ci in classes {
			for m in ci.methods {
				if cmethods[m].live {
					em_progress_total += 1
				}
			}
		}
	}
	em_emit_bodies_and_thunks(stmts)

	em_ret = TY_INVALID
	em_init_reset()
	for nd in nodes {
		if nd.kind == .Try {
			em_vol_temps = true
			break
		}
	}
	emf_init()
	emf_globals_register()
	for s, si in stmts {
		if pr_skip_stmts[s] || em_post_stmt_is_noop(s) {
			continue
		}
		if (si & 63) == 0 && progress_stage_due() {
			progress_stage_update("module init (%d/%d statements)", si + 1, len(stmts))
		}
		em_init_switch(em_stmt_owner(s))
		if nodes[s].kind == .Func_Def {
			emf_def_stmt(s)
		} else {
			em_stmt(s)
		}
		free_all(context.temp_allocator)
	}
	em_init_close()
	gc_root_calls := em_gc_emit_roots()
	em_tmp = 0
	em_ln("static void canopy_main(int argc, char **argv) {")
	em_ind = 1
	if len(em_sbox_order) > 0 {
		em_ln("canopy_sbox_init();")
	}
	for cid in 0 ..< len(classes) {
		if !em_cls_live[cid] {
			continue
		}
		for b in classes[cid].bases {
			if b.native {
				for nb in NATIVE_BASES {
					if intern(nb.c_class) == b.name {
						em_use_native_mod(nb.module)
					}
				}
			}
		}
	}
	if len(em_native_mods) > 0 {
		mods := make([dynamic]string, context.temp_allocator)
		for k in em_native_mods {
			append(&mods, k)
		}
		slice.sort(mods[:])
		for m in mods {
			em_ln(fmt.tprintf("rt_reg_mod_%s();", m))
		}
	}
	if (("sys" in em_native_mods) || ("_eval" in em_native_mods) || em_mod_obj_used) && len(ld_modules) > 1 {
		Mod_Reg :: struct {
			name:    string,
			init_fn: string,
		}
		mregs := make([dynamic]Mod_Reg, 0, len(ld_modules), context.temp_allocator)
		append(&mregs, Mod_Reg{name = "__main__", init_fn = "NULL"})
		for mi in 1 ..< len(ld_modules) {
			mn := ld_modules[mi].shown_name if ld_modules[mi].shown_name != "" else ld_modules[mi].name_text
			if mn == "" {
				continue
			}
			if ld_modules[mi].dyn {
				if ld_modules[mi].dyn_name != 0 {
					for inst in ck_insts {
						if inst.used && nodes[inst.node].a == ld_modules[mi].dyn_name && len(list_get(nodes[inst.node].b)) == 0 && types[types[nodes[inst.node].type].a].kind == .None {
							append(&mregs, Mod_Reg{name = mn, init_fn = inst.cname})
							break
						}
					}
				}
				continue
			}
			if !em_sys_mod_live[mi] {
				continue
			}
			append(&mregs, Mod_Reg{name = mn, init_fn = "NULL"})
		}
		em_ln(fmt.tprintf("static const rt_mod_reg_desc canopy_mregs[%d] = {{", len(mregs)))
		em_ind += 1
		for mr in mregs {
			em_ln(fmt.tprintf("{{ %s, %s }},", emf_c_lit(mr.name), mr.init_fn))
		}
		em_ind -= 1
		em_ln("};")
		em_ln(fmt.tprintf("rt_mod_register_batch(canopy_mregs, %d);", len(mregs)))
		has_tp := false
		for mi in 1 ..< len(ld_modules) {
			if ld_modules[mi].is_third_party && (em_sys_mod_live[mi] || em_live_mods[mi]) {
				has_tp = true
				break
			}
		}
		if has_tp && len(ld_site_paths) > 0 && ("sys" in em_native_mods) {
			em_ln("{ rt_list *canopy_sp = rt_val_list_ptr(rt_native_attr(\"sys\", \"path\"));")
			em_ind += 1
			for sp in ld_site_paths {
				em_ln(fmt.tprintf("rt_list_append(canopy_sp, rt_val_str((rt_str){{ %s, %d }}));", emf_c_lit(sp), len(sp)))
			}
			em_ind -= 1
			em_ln("}")
		}
	}
	for name in gc_root_calls {
		em_ln(name, "();")
	}
	if em_aic_count > 0 || em_cic_count > 0 || em_sic_count > 0 {
		aic_arg := "canopy_aic" if em_aic_count > 0 else "NULL"
		cic_arg := "canopy_cic" if em_cic_count > 0 else "NULL"
		sic_arg := "canopy_sic" if em_sic_count > 0 else "NULL"
		em_ln(fmt.tprintf("rt_gc_register_ic_tables(%s, %d, %s, %d, %s, %d, &rt_mro_epoch);", aic_arg, em_aic_count, cic_arg, em_cic_count, sic_arg, em_sic_count))
	}
	if len(em_cached_order) > 0 {
		max_nm_len := 0
		for id in em_cached_order {
			if l := len(intern_get(id)); l > max_nm_len {
				max_nm_len = l
			}
		}
		if max_nm_len <= 3900 {
			nm_lits := make([]string, len(em_cached_order), context.temp_allocator)
			nm_lens := make([]int, len(em_cached_order), context.temp_allocator)
			for id, idx in em_cached_order {
				text := intern_get(id)
				nm_lits[idx] = emf_c_lit(text)
				nm_lens[idx] = len(text)
			}
			nm_buf := strings.builder_make(context.temp_allocator)
			nchunks := em_write_str_pool(&nm_buf, "canopy_nm", nm_lits, nm_lens, "    ")
			strings.write_string(&em_out, strings.to_string(nm_buf))
			em_ln(fmt.tprintf("rt_nm_init(canopy_nm, canopy_nm_chunks, %d, canopy_nm_lens);", nchunks))
		} else {
			em_ln(fmt.tprintf("static const rt_str canopy_nm_strs[%d] = {{", len(em_cached_order)))
			em_ind += 1
			row := strings.builder_make(context.temp_allocator)
			for id, idx in em_cached_order {
				text := intern_get(id)
				if idx % 8 == 0 {
					strings.builder_reset(&row)
				} else {
					strings.write_string(&row, " ")
				}
				fmt.sbprintf(&row, "{{ %s, %d }},", emf_c_lit(text), len(text))
				if idx % 8 == 7 || idx + 1 == len(em_cached_order) {
					em_ln(strings.to_string(row))
				}
			}
			em_ind -= 1
			em_ln("};")
			em_ln(fmt.tprintf("for (size_t i = 0; i < %d; i++) canopy_nm[i] = rt_name_intern(canopy_nm_strs[i]);", len(em_cached_order)))
		}
	}
	em_ln("rt_init_args(argc, argv);")
	if pybridge_enabled {
		pyb_paths := pybridge_runtime_paths()
		if len(pyb_paths) > 0 {
			em_ln(fmt.tprintf("static const char *const canopy_pyb_paths[%d] = {{", len(pyb_paths)))
			em_ind += 1
			for p in pyb_paths {
				em_ln(emf_c_lit(p), ",")
			}
			em_ind -= 1
			em_ln("};")
			em_ln(fmt.tprintf("rt_pybridge_configure(%s, %s, canopy_pyb_paths, %d);", emf_c_lit(pybridge_cfg.python_exe), emf_c_lit(pybridge_cfg.base_prefix), len(pyb_paths)))
		} else {
			em_ln(fmt.tprintf("rt_pybridge_configure(%s, %s, NULL, 0);", emf_c_lit(pybridge_cfg.python_exe), emf_c_lit(pybridge_cfg.base_prefix)))
		}
	}
	for name in em_init_calls {
		em_ln(name, "();")
	}
	em_ln("rt_finish();")
	em_ind = 0
	em_ln("}")
	em_ln()
	em_ln("int main(int argc, char **argv) {")
	em_ind = 1
	em_ln("rt_run_main(canopy_main, argc, argv);")
	em_ln("return 0;")
	em_ind = 0
	em_ln("}")
	if len(em_cast_used) > 0 || len(em_cached_order) > 0 || em_aic_count > 0 || em_sic_count > 0 || em_cic_count > 0 || len(em_sbox_order) > 0 || len(em_mod_roots_owners) > 0 {
		defs := strings.builder_make(context.temp_allocator)
		if len(em_mod_roots_owners) > 0 {
			mowners := make([dynamic]int, context.temp_allocator)
			for o in em_mod_roots_owners {
				append(&mowners, o)
			}
			slice_sort_ints(mowners[:])
			for o in mowners {
				fmt.sbprintf(&defs, "rt_gc_mod_roots canopy_m%d_roots;\n", ld_tag(o))
			}
		}
		if len(em_cached_order) > 0 {
			fmt.sbprintf(&defs, "const rt_name *canopy_nm[%d];\n", len(em_cached_order))
		}
		if em_aic_count > 0 {
			fmt.sbprintf(&defs, "rt_attr_ic canopy_aic[%d];\n", em_aic_count)
		}
		if em_sic_count > 0 {
			fmt.sbprintf(&defs, "rt_setattr_ic canopy_sic[%d];\n", em_sic_count)
		}
		if em_cic_count > 0 {
			fmt.sbprintf(&defs, "rt_call_ic canopy_cic[%d];\n", em_cic_count)
		}
		if len(em_sbox_order) > 0 {
			fmt.sbprintf(&defs, "rt_str_box canopy_sbox[%d];\n", len(em_sbox_order))
			sbox_lens := make([]int, len(em_sbox_order), context.temp_allocator)
			for lit, idx in em_sbox_order {
				sbox_lens[idx] = em_c_lit_byte_len(lit)
			}
			strings.write_string(&defs, "void canopy_sbox_init(void) {\n")
			nchunks := em_write_str_pool(&defs, "sbox", em_sbox_order[:], sbox_lens, "    ")
			fmt.sbprintf(&defs, "    rt_sbox_init(canopy_sbox, sbox_chunks, %d, sbox_lens);\n", nchunks)
			strings.write_string(&defs, "}\n")
		}
		for cid in em_cast_used {
			strings.write_string(&defs, emc_cast_def(cid))
		}
		_, _ = inject_at_elems(&em_out.buf, casts_at, ..transmute([]u8)strings.to_string(defs))
	}
	if em_need_check_num {
		_, _ = inject_at_elems(&em_out.buf, helper_at, ..transmute([]u8)string(EM_CHECK_NUM_HELPER))
	}
	return strings.to_string(em_out)
}

// ---------------------------------------------------------------------------
// Function instances, function values, slots and `globals()` (milestone 2, items 4 and 5).
// See 'Checker output contract: instances and function values (milestone 2, round 2)' in src/checker.odin.
// The checker's tables `ck_tmpls` / `ck_insts` say which C functions exist. While `ck_insts` is empty the emitter keeps
// the milestone-1 path (one C function per module-level `def`).
// ---------------------------------------------------------------------------

// Emit one `canopy_m<T>_gc_roots(void)` per module registering every static/global variable in that module
// that can hold a GC heap pointer (module globals, function records, default arrays, and class tables).
// Keeping each module's roots in its own function preserves split-module builds and object cache reuse.
em_gc_emit_roots :: proc() -> []string {
	ents_by_owner := make(map[int][dynamic]string, allocator = context.temp_allocator)
	cls_by_owner := make(map[int][dynamic]string, allocator = context.temp_allocator)
	add_ent :: proc(m: ^map[int][dynamic]string, owner: int, entry: string) {
		if owner not_in m^ {
			m[owner] = make([dynamic]string, context.temp_allocator)
		}
		list := &m[owner]
		append(list, entry)
	}
	for gsym, gid in symbols {
		if gsym.kind != .Global || !em_sym_live[gid] {
			continue
		}
		#partial switch types[gsym.type].kind {
		case .None, .Bool, .Float:
			continue
		}
		vname := fmt.tprintf("py_%s", intern_get(gsym.name))
		add_ent(&ents_by_owner, split_tag_owner(vname), fmt.tprintf("    {{ &%s, sizeof %s }},", vname, vname))
	}
	for tm in ck_tmpls {
		if !emf_needs_record(tm) {
			continue
		}
		inst := ck_insts[tm.dyn_inst]
		owner := split_tag_owner(inst.cname)
		add_ent(&ents_by_owner, owner, fmt.tprintf("    {{ &%s__fn, sizeof %s__fn }},", inst.cname, inst.cname))
		if emf_param_defaults(inst.node) > 0 {
			add_ent(&ents_by_owner, owner, fmt.tprintf("    {{ %s__dflt, sizeof %s__dflt }},", inst.cname, inst.cname))
		}
	}
	for cid in 0 ..< len(classes) {
		if !em_cls_live[cid] {
			continue
		}
		ci := classes[cid]
		cls := emc_cls(u32(cid))
		dname := fmt.tprintf("cls_%s_desc", cls)
		cowner := split_tag_owner(dname)
		add_ent(&cls_by_owner, cowner, dname)
		for m in ci.methods {
			if !cmethods[m].needs_slot {
				continue
			}
			cn := emc_cnames[m]
			mowner := split_tag_owner(cn)
			add_ent(&ents_by_owner, mowner, fmt.tprintf("    {{ &%s__fn, sizeof %s__fn }},", cn, cn))
			if emf_param_defaults(cmethods[m].node) > 0 {
				add_ent(&ents_by_owner, mowner, fmt.tprintf("    {{ %s__dflt, sizeof %s__dflt }},", cn, cn))
			}
		}
	}
	owner_set := make(map[int]struct{}, context.temp_allocator)
	for o in ents_by_owner {
		owner_set[o] = {}
		em_mod_roots_owners[o] = {}
	}
	for o in cls_by_owner {
		owner_set[o] = {}
	}
	owners := make([dynamic]int, context.temp_allocator)
	for o in owner_set {
		append(&owners, o)
	}
	slice_sort_ints(owners[:])
	calls := make([dynamic]string, context.temp_allocator)
	for o in owners {
		tag := ld_tag(o)
		ents := ents_by_owner[o]
		if len(ents) > 0 {
			em_ind = 0
			em_ln(fmt.tprintf("static const rt_gc_root_ent canopy_m%d_root_ents[] = {{", tag))
			for e in ents {
				em_ln(e)
			}
			em_ln("};")
		}
		name := fmt.tprintf("canopy_m%d_gc_roots", tag)
		append(&calls, name)
		em_ind = 0
		em_ln("static void ", name, "(void) {")
		em_ind = 1
		if len(ents) > 0 {
			em_ln(fmt.tprintf("canopy_m%d_roots.ents = canopy_m%d_root_ents;", tag, tag))
			em_ln(fmt.tprintf("canopy_m%d_roots.nents = %d;", tag, len(ents)))
			em_ln(fmt.tprintf("rt_gc_register_mod_roots(&canopy_m%d_roots);", tag))
		}
		for dname in cls_by_owner[o] {
			em_ln("rt_gc_register_class(&", dname, ");")
		}
		em_ind = 0
		em_ln("}")
		em_ln()
	}
	return calls[:]
}

em_tmpl_of_tm_sym: map[u32]int // tm.sym -> first index in ck_tmpls (built before prune_program)
em_func_locals:    map[u32][dynamic]u32 // Func_Def node -> local symbol IDs in ascending order
em_sym_names:      map[string]struct{} // intern_get(sym.name) for all non-.Invalid symbols
em_flag_names:     map[u32]string // interned symbol name -> memoized flag C name (in c_arena)

emf_index_tmpls :: proc() {
	if em_tmpl_of_tm_sym == nil {
		em_tmpl_of_tm_sym = make(map[u32]int, len(ck_tmpls))
	} else {
		clear(&em_tmpl_of_tm_sym)
	}
	for tm, j in ck_tmpls {
		if tm.sym not_in em_tmpl_of_tm_sym {
			em_tmpl_of_tm_sym[tm.sym] = j
		}
	}
}

// Index in ck_insts of the used instance whose Func symbol is `sym`, or -1.
emf_inst_index :: proc(sym: u32) -> int {
	if k, ok := ck_inst_of_sym_map[sym]; ok && ck_insts[k].used && ck_insts[k].sym == sym {
		return k
	}
	return -1
}

// Index in ck_tmpls of the template of a module-level `def` node, or -1.
emf_tmpl_of_def :: proc(def: u32) -> int {
	if k, ok := ck_tmpl_of_node[def]; ok && ck_tmpls[k].lambda_node == 0 && ck_tmpls[k].node == def {
		return k
	}
	return -1
}

// Index in ck_tmpls of the template that a Func symbol (an instance symbol or the template's own symbol) belongs to, or -1.
emf_tmpl_of_sym :: proc(sym: u32) -> int {
	k := emf_inst_index(sym)
	if k >= 0 {
		return ck_insts[k].tmpl
	}
	if j, ok := em_tmpl_of_tm_sym[sym]; ok {
		return j
	}
	return -1
}

// The checker may build its C names in a scratch allocator: keep our own copies in the C text's arena.
emf_prepare :: proc() {
	for &inst in ck_insts {
		inst.cname = strings.clone(inst.cname, vmem.arena_allocator(&c_arena))
	}
	if em_func_locals == nil {
		em_func_locals = make(map[u32][dynamic]u32)
	} else {
		clear(&em_func_locals)
	}
	if em_sym_names == nil {
		em_sym_names = make(map[string]struct{}, len(symbols))
	} else {
		clear(&em_sym_names)
	}
	if em_flag_names == nil {
		em_flag_names = make(map[u32]string)
	} else {
		clear(&em_flag_names)
	}
	for sym, sid in symbols {
		if sym.kind != .Invalid {
			em_sym_names[intern_get(sym.name)] = {}
		}
		if sym.kind == .Local {
			list := &em_func_locals[sym.func]
			if list == nil {
				em_func_locals[sym.func] = make([dynamic]u32, 0, 4)
				list = &em_func_locals[sym.func]
			}
			append(list, u32(sid))
		}
	}
	for inst in ck_insts {
		if strings.has_prefix(inst.cname, "py_") {
			em_sym_names[inst.cname[3:]] = {}
		}
	}
	// Pre-populate read-only lookup caches before parallel emission starts.
	em_id_aiter = intern("__aiter__")
	em_id_anext = intern("__anext__")
	for sym, sid in symbols {
		if sym.kind == .Global || sym.kind == .Local || sym.kind == .Param {
			_ = em_flag_name(u32(sid))
		}
	}
	for mi in 0 ..< len(ld_modules) {
		_ = ld_tag(mi)
	}
	if source_is_combined {
		for u in source_units {
			_ = ld_pos_is_lib_or_tp(u.base)
		}
	}
}

// Write one byte into a C string literal, escaping everything except safe printable ASCII as 3-digit octal.
em_write_c_byte :: proc(sb: ^strings.Builder, c: byte) {
	if c >= 0x20 && c < 0x7f && c != '"' && c != '\\' && c != '?' {
		strings.write_byte(sb, c)
	} else {
		strings.write_byte(sb, '\\')
		strings.write_byte(sb, '0' + (c >> 6))
		strings.write_byte(sb, '0' + ((c >> 3) & 7))
		strings.write_byte(sb, '0' + (c & 7))
	}
}

// A C string literal with every byte but printable ASCII (and `"`, `\`, `?`) as a 3-digit octal escape.
emf_c_lit :: proc(text: string) -> string {
	sb := strings.builder_make_len_cap(0, len(text) + 2, context.temp_allocator)
	strings.write_byte(&sb, '"')
	n := len(text)
	k := 0
	for k < n {
		run := k
		for k < n {
			c := text[k]
			if c >= 0x20 && c < 0x7f && c != '"' && c != '\\' && c != '?' {
				k += 1
			} else {
				break
			}
		}
		if k > run {
			strings.write_string(&sb, text[run:k])
		}
		if k < n {
			em_write_c_byte(&sb, text[k])
			k += 1
		}
	}
	strings.write_byte(&sb, '"')
	return strings.to_string(sb)
}

// An unused temp must be mentioned, or the C compiler warns.

// Decoded byte length of a quoted C string literal `lit` ("...").
em_c_lit_byte_len :: proc(lit: string) -> int {
	n := len(lit)
	if n < 2 || lit[0] != '"' || lit[n - 1] != '"' {
		return 0
	}
	total := 0
	i := 1
	end := n - 1
	for i < end {
		if lit[i] == '\\' && i + 1 < end {
			i += 1
			c := lit[i]
			if c >= '0' && c <= '7' {
				i += 1
				if i < end && lit[i] >= '0' && lit[i] <= '7' {
					i += 1
					if i < end && lit[i] >= '0' && lit[i] <= '7' {
						i += 1
					}
				}
			} else if c == 'x' {
				i += 1
				for i < end && ((lit[i] >= '0' && lit[i] <= '9') || (lit[i] >= 'a' && lit[i] <= 'f') || (lit[i] >= 'A' && lit[i] <= 'F')) {
					i += 1
				}
			} else {
				i += 1
			}
			total += 1
		} else {
			i += 1
			total += 1
		}
	}
	return total
}

// Emit a compact NUL-delimited chunked string pool (`<prefix>_chunks[]`) and `uint16_t` length table (`<prefix>_lens[]`).
// Each chunk stays <= 3900 decoded bytes to stay strictly under ISO C11's 4095-byte string literal limit.
em_write_str_pool :: proc(sb: ^strings.Builder, prefix: string, lits: []string, lens: []int, indent: string) -> int {
	Chunk :: struct {
		body:  string,
		count: int,
	}
	chunks := make([dynamic]Chunk, 0, len(lits) / 32 + 1, context.temp_allocator)
	cb := strings.builder_make(context.temp_allocator)
	cur_bytes := 0
	cur_count := 0
	for lit, idx in lits {
		blen := lens[idx]
		inner := lit[1:len(lit) - 1] if len(lit) >= 2 else ""
		need := blen + (1 if cur_count > 0 else 0)
		if cur_count > 0 && cur_bytes + need > 3900 {
			append(&chunks, Chunk{body = strings.clone(strings.to_string(cb), context.temp_allocator), count = cur_count})
			strings.builder_reset(&cb)
			cur_bytes = 0
			cur_count = 0
			need = blen
		}
		if cur_count > 0 {
			strings.write_string(&cb, "\\000")
		}
		strings.write_string(&cb, inner)
		cur_bytes += need
		cur_count += 1
	}
	if cur_count > 0 {
		append(&chunks, Chunk{body = strings.clone(strings.to_string(cb), context.temp_allocator), count = cur_count})
	}
	fmt.sbprintf(sb, "%sstatic const rt_str_chunk %s_chunks[%d] = {{\n", indent, prefix, len(chunks))
	for ch in chunks {
		fmt.sbprintf(sb, "%s    {{ \"%s\", %du }},\n", indent, ch.body, ch.count)
	}
	fmt.sbprintf(sb, "%s}};\n", indent)
	fmt.sbprintf(sb, "%sstatic const uint16_t %s_lens[%d] = {{\n", indent, prefix, len(lens))
	for l, idx in lens {
		if idx % 24 == 0 {
			fmt.sbprintf(sb, "%s    ", indent)
		}
		fmt.sbprintf(sb, "%d,", l)
		if idx % 24 == 23 || idx + 1 == len(lens) {
			strings.write_byte(sb, '\n')
		}
	}
	fmt.sbprintf(sb, "%s}};\n", indent)
	return len(chunks)
}
emf_discard :: proc(v: string) {
	if em_is_temp(v) {
		em_ln("(void)", v, ";")
	}
}

// The number of parameters of a Func_Def node that have a default (the defaults are the last parameters).
emf_param_defaults :: proc(fn: u32) -> int {
	params := list_get(nodes[fn].b)
	count := 0
	for k in 0 ..< param_npos(params) {
		_, def := param_split(params[3 * k + 1])
		if def != 0 {
			count += 1
		}
	}
	return count
}

// A template that needs an rt_func record and a thunk: it escapes as a value and its dyn instance is emitted.
emf_needs_record :: proc(tm: Func_Template) -> bool {
	return tm.escapes && tm.dyn_inst >= 0 && ck_insts[tm.dyn_inst].used
}

// The C variable that holds the rt_func * of a template (set in main, see emf_init).
emf_func_record :: proc(t: int, pos: u32) -> string {
	if !emf_needs_record(ck_tmpls[t]) {
		em_internal(pos, "a function used as a value has no thunk instance")
	}
	return fmt.tprintf("%s__fn", ck_insts[ck_tmpls[t].dyn_inst].cname)
}

// `name` read as a value: the boxed rt_func of the function.
emf_func_value :: proc(sym: u32, pos: u32) -> string {
	t := emf_tmpl_of_sym(sym)
	if t < 0 {
		em_internal(pos, "a function used as a value has no template")
	}
	return em_temp(TY_VALUE, fmt.tprintf("rt_val_func(%s)", emf_func_record(t, pos)))
}

// A Lambda expression: its template's function value (Lambda.c = the symbol of its instance).
emf_lambda_value :: proc(n: Node) -> string {
	k := emf_inst_index(n.c)
	if k < 0 {
		em_internal(n.pos, "a lambda without an instance")
	}
	em_fill_name_defaults(ck_tmpls[ck_insts[k].tmpl])
	return em_temp(TY_VALUE, fmt.tprintf("rt_val_func(%s)", emf_func_record(ck_insts[k].tmpl, n.pos)))
}

// Prototypes of the C functions: one per used instance (or per `def` while the checker has no instance table).
emf_prototypes :: proc(stmts: []u32) {
	// no instance at all: every def is a template that nothing calls (its body was never typed), nothing to declare
	_ = stmts
	for inst in ck_insts {
		if inst.used {
			em_ln(em_signature(inst.node, inst.cname), ";")
		}
	}
}

emf_bodies :: proc(stmts: []u32) {
	_ = stmts
	for inst in ck_insts {
		if inst.used {
			em_progress_done += 1
			if progress_stage_due() {
				progress_stage_update("%d/%d functions", em_progress_done, em_progress_total)
			}
			em_function(inst.node, inst.cname)
			free_all(context.temp_allocator)
		}
	}
}

// File-scope variables of the rt_func records: the record pointer, the parameter names (for CPython's
// `missing 1 required positional argument: 'y'`) and the default values.
emf_decls :: proc() {
	for tm in ck_tmpls {
		if !emf_needs_record(tm) {
			continue
		}
		inst := ck_insts[tm.dyn_inst]
		params := list_get(nodes[inst.node].b)
		em_ln("static rt_func *", inst.cname, "__fn;")
		em_sig_decl(inst.cname, params)
		defaults := emf_param_defaults(inst.node)
		if defaults > 0 {
			em_ln("static rt_val ", inst.cname, fmt.tprintf("__dflt[%d];", defaults))
			npos := param_npos(params)
			first := npos - defaults
			for k in first ..< npos {
				_, def := param_split(params[3 * k + 1])
				if nodes[def].kind == .Name && nodes[def].b != 0 && symbols[nodes[def].b].kind == .Global {
					links := em_dflt_links[nodes[def].b]
					append(&links, Em_Dflt_Link{cname = inst.cname, slot = k - first})
					em_dflt_links[nodes[def].b] = links
				}
			}
		}
	}
	free_all(context.temp_allocator)
}

// Direct-arity call_kind for rt_func when the C function takes 0..8 plain rt_val arguments (no kwonly defaults)
// and returns a standard type, eliminating the per-function __thunk wrapper completely.
// Encoding: 0 = RT_CK_THUNK (emit thunk), else (ret_kind << 4) | arity.
em_direct_call_kind :: proc(fn_node: u32, ft: Type) -> u8 {
	ptypes := list_get(ft.b)
	arity := len(ptypes)
	if arity > 8 {
		return 0
	}
	params := list_get(nodes[fn_node].b)
	for pt, k in ptypes {
		if types[pt].kind != .Value {
			return 0
		}
		_, d := param_split(params[3 * k + 1])
		if param_kwonly(params[3 * k + 1]) && d != 0 {
			return 0
		}
	}
	ret_kind: u8 = 0
	#partial switch types[ft.a].kind {
	case .Value: ret_kind = 1
	case .None:  ret_kind = 2
	case .Bool:  ret_kind = 3
	case .Str:   ret_kind = 4
	case .List:  ret_kind = 5
	case .Dict:  ret_kind = 6
	case .Tuple: ret_kind = 7
	case .Int:   ret_kind = 8
	case .Float: ret_kind = 9
	case:        return 0
	}
	return (ret_kind << 4) | u8(arity)
}

// Pack parameter names as one comma-separated C string literal ("self,x") for __TEXT.__cstring deduplication.
em_pack_pnames :: proc(params: []u32) -> string {
	count := len(params) / 3
	if count == 0 {
		return "NULL"
	}
	sb := strings.builder_make(context.temp_allocator)
	for k in 0 ..< count {
		if k > 0 {
			strings.write_byte(&sb, ',')
		}
		strings.write_string(&sb, intern_get(params[3 * k]))
	}
	return emf_c_lit(strings.to_string(sb))
}

// Emit one `static rt_val <cname>__thunk(rt_val *args, int64_t nargs)` wrapper for a function or method.
em_emit_thunk :: proc(cname: string, fn_node: u32, ft: Type, label: string) {
	if em_direct_call_kind(fn_node, ft) != 0 {
		return
	}
	ptypes := list_get(ft.b)
	em_tmp = 0
	em_ln("static rt_val ", cname, "__thunk(rt_val *args, int64_t nargs) {")
	em_ind = 1
	em_ln("(void)args;")
	em_ln("(void)nargs;")
	atoms := em_thunk_atoms(fn_node, ptypes, label)
	call := fmt.tprintf("%s(%s)", cname, strings.join(atoms, ", ", context.temp_allocator))
	if types[ft.a].kind == .None {
		em_ln(call, ";")
		em_ln("return rt_val_none();")
	} else {
		r := em_temp(ft.a, call)
		em_ln("return ", em_box(r, ft.a), ";")
	}
	em_ind = 0
	em_ln("}")
	em_ln()
}

// `rt_val <cname>__thunk(rt_val *args, int64_t nargs)`: the dynamic calling convention. The runtime has checked the
// argument count and filled in the defaults, so args holds exactly one boxed value per parameter.
emf_thunks :: proc() {
	for tm, ti in ck_tmpls {
		if !emf_needs_record(tm) {
			continue
		}
		em_emit_one_func_thunk(ti)
		free_all(context.temp_allocator)
	}
}

// In main, before the module statements: create the rt_func records (defaults are boxed constants).
em_func_co_flags :: proc(flags: Node_Flags) -> int {
	if .Async_Gen in flags {
		return 0x200
	}
	if .Coroutine in flags {
		return 0x80
	}
	if .Generator in flags {
		return 0x20
	}
	return 0
}

emf_init :: proc() {
	run := make([dynamic]int, 0, 64, context.temp_allocator)
	flush_run :: proc(run: ^[dynamic]int, owner: int) {
		if len(run^) == 0 {
			return
		}
		em_init_switch(owner)
		for ti in run^ {
			tm := ck_tmpls[ti]
			inst := ck_insts[tm.dyn_inst]
			params := list_get(nodes[inst.node].b)
			count := param_npos(params)
			defaults := emf_param_defaults(inst.node)
			first := count - defaults
			for k in first ..< count {
				_, def := param_split(params[3 * k + 1])
				if nodes[def].kind == .Name {
					continue
				}
				v := em_lower(def)
				em_ln(inst.cname, fmt.tprintf("__dflt[%d] = ", k - first), em_box(v, nodes[def].type), ";")
			}
		}
		em_ln("{")
		em_ind += 1
		em_ln(fmt.tprintf("static const rt_func_desc fdescs[%d] = {{", len(run^)))
		em_ind += 1
		for ti in run^ {
			tm := ck_tmpls[ti]
			inst := ck_insts[tm.dyn_inst]
			params := list_get(nodes[inst.node].b)
			count := param_npos(params)
			defaults := emf_param_defaults(inst.node)
			dflt := fmt.tprintf("%s__dflt", inst.cname) if defaults > 0 else "NULL"
			pnames := em_pack_pnames(params)
			sig := fmt.tprintf("&%s__sig", inst.cname) if em_sig_needed(params) else "NULL"
			cf := em_func_co_flags(nodes[inst.node].flags)
			ck := em_direct_call_kind(inst.node, types[symbols[inst.sym].type])
			target := inst.cname if ck != 0 else fmt.tprintf("%s__thunk", inst.cname)
			em_ln(fmt.tprintf("{{ &%s__fn, (rt_fn_ptr)%s, %s, %s, %s, %s, %d, %d, %d, %d }},",
				inst.cname, target, emf_c_lit(display_qual(tm.name, "")), pnames, sig, dflt, count, defaults, cf, ck))
		}
		em_ind -= 1
		em_ln("};")
		em_mod_roots_owners[owner] = {}
		em_ln(fmt.tprintf("rt_funcs_init(fdescs, %d, &canopy_m%d_roots);", len(run^), ld_tag(owner)))
		em_ind -= 1
		em_ln("}")
		clear(run)
	}
	cur_owner := -1
	for tm, ti in ck_tmpls {
		if !emf_needs_record(tm) {
			continue
		}
		owner := split_tag_owner(ck_insts[tm.dyn_inst].cname)
		if len(run) > 0 && owner != cur_owner {
			flush_run(&run, cur_owner)
		}
		cur_owner = owner
		append(&run, ti)
	}
	if len(run) > 0 {
		flush_run(&run, cur_owner)
	}
	free_all(context.temp_allocator)
}

// The module-level `def` statement of a SLOT name: the global holds the function value from here on.
// Every other `def` generates no statement code.
emf_def_stmt :: proc(s: u32) {
	if len(ck_insts) == 0 {
		return
	}
	t := emf_tmpl_of_def(s)
	if t < 0 {
		return
	}
	if !emf_needs_record(ck_tmpls[t]) {
		return
	}
	em_fill_name_defaults(ck_tmpls[t])
	if !ck_tmpls[t].slot {
		return
	}
	slot := ck_tmpls[t].slot_sym
	if slot == 0 {
		em_internal(nodes[s].pos, "a slot definition without its global")
	}
	em_ln("py_", intern_get(symbols[slot].name), " = rt_val_func(", emf_func_record(t, nodes[s].pos), ");")
	if symbols[slot].needs_set_flag {
		em_ln(em_flag_name(slot), " = true;")
	}
	em_emit_mod_dirty(split_tag_owner(fmt.tprintf("py_%s", intern_get(symbols[slot].name))))
}

// Module-level names that `globals()[...]` can address are registered with their address (type Value only).
emf_globals_register :: proc() {
	if !em_has_globals_call && !em_post_native_mods["_eval"] {
		return
	}
	for gsym, gid in symbols {
		if gsym.kind != .Global || !em_sym_live[gid] || gsym.glob == 0 || types[gsym.type].kind != .Value {
			continue
		}
		name := intern_get(gsym.name)
		owner := split_tag_owner(name)
		em_init_switch(owner)
		em_mod_roots_owners[owner] = {}
		bound := "NULL"
		if gsym.needs_set_flag {
			bound = fmt.tprintf("(uint8_t *)&%s", em_flag_name(u32(gid)))
		}
		em_ln("rt_globals_register_mod(", emf_c_lit(name), ", &py_", name, ", ", bound, fmt.tprintf(", &canopy_m%d_roots);", ld_tag(owner)))
	}
}

emf_value_call :: proc(n: Node) -> string {
	f := em_lower(n.a)
	ft := nodes[n.a].type
	if strings.has_prefix(f, "py_") && types[ft].kind != .None {
		f = em_temp(ft, f) // an argument may rebind the variable: the call uses the value read first
	}
	args := list_get(n.b)
	kws := list_get(n.c)
	needs_ex := len(kws) > 0
	for a in args {
		if nodes[a].kind == .Starred {
			needs_ex = true
		}
	}
	if needs_ex {
		// keyword arguments and `*xs` / `**d`: the positional list (every positional operand and `*xs`, in source order) is built first,
		// then the keyword dict (every `name=v` and `**d`, in source order), as CPython evaluates them; the runtime binds them
		fv := em_temp(TY_VALUE, em_box(f, ft))
		pos := em_temp(TY_LIST, "rt_list_new()")
		kwd := "NULL"
		if len(kws) > 0 {
			kwd = em_temp(TY_DICT, "rt_dict_new()")
		}
		ai := 0
		ki := 0
		for ai < len(args) || ki + 1 < len(kws) {
			if ai < len(args) {
				a := args[ai]
				ai += 1
				if nodes[a].kind == .Starred {
					inner := nodes[a].a
					x := em_lower(inner)
					em_ln("rt_star_extend(", pos, ", ", em_box(x, nodes[inner].type), ");")
				} else {
					x := em_lower(a)
					em_ln("rt_list_append(", pos, ", ", em_box(x, nodes[a].type), ");")
				}
				continue
			}
			k := ki
			ki += 2
			x := em_lower(kws[k + 1])
			boxed := em_box(x, nodes[kws[k + 1]].type)
			if kws[k] == 0 {
				em_ln("rt_kwargs_merge(", kwd, ", ", boxed, ", ", fv, ");")
			} else {
				em_ln("rt_kwargs_set_c(", kwd, ", ", emf_c_lit(intern_get(kws[k])), ", ", boxed, ", ", fv, ");")
			}
		}
		r := em_temp(TY_VALUE, fmt.tprintf("rt_call_ex(%s, %s, %s)", fv, pos, kwd))
		return em_coerce_atom(r, TY_VALUE, n.type, n.pos)
	}
	boxed := make([]string, len(args), context.temp_allocator)
	for a, k in args {
		boxed[k] = em_lower(a)
	}
	for a, k in args {
		boxed[k] = em_box(boxed[k], nodes[a].type)
	}
	arr := "NULL"
	if len(args) > 0 {
		arr = em_array(boxed)
	}
	r := em_temp(TY_VALUE, fmt.tprintf("rt_val_call(%s, %s, %d)", em_box(f, ft), arr, len(args)))
	return em_coerce_atom(r, TY_VALUE, n.type, n.pos)
}

// `globals()[key]` as a value.
emf_globals_load :: proc(n: Node) -> string {
	key := em_lower(n.b)
	r := em_temp(TY_VALUE, fmt.tprintf("rt_globals_getitem(%s)", em_box(key, nodes[n.b].type)))
	return em_coerce_atom(r, TY_VALUE, n.type, n.pos)
}

// ---- operations that are ill-typed in a specialised copy (P2): operands first, then the TypeError / AttributeError ----

emf_flagged :: proc(i: u32) -> bool {
	return i != 0 && .Rt_Error in nodes[i].flags
}

// raise the error recorded for node i
emf_rt_fail :: proc(i: u32) {
	err, ok := ck_rt_errors[i]
	if !ok {
		em_internal(nodes[i].pos, "a run-time error node without a recorded message")
	}
	em_ln("rt_fail(", emf_c_lit(err.kind), ", ", emf_c_lit(err.message), ");")
}

// the parts of a subscript index (a slice has up to three)
emf_index_operands :: proc(b: u32) {
	if nodes[b].kind == .Slice {
		for p in ([3]u32{nodes[b].a, nodes[b].b, nodes[b].c}) {
			if p != 0 {
				emf_discard(em_lower(p))
			}
		}
		return
	}
	emf_discard(em_lower(b))
}

// the object and the index of an assignment / del target
emf_target_operands :: proc(target: u32) {
	tn := nodes[target]
	#partial switch tn.kind {
	case .Subscript:
		emf_discard(em_lower(tn.a))
		emf_index_operands(tn.b)
	case .Attribute:
		emf_discard(em_lower(tn.a))
	}
}

// Evaluate the operands of expression node i as its normal form would, left to right.
emf_operands :: proc(i: u32) {
	n := nodes[i]
	#partial switch n.kind {
	case .Binary:
		emf_discard(em_lower(n.a))
		emf_discard(em_lower(n.b))
	case .Unary:
		emf_discard(em_lower(n.a))
	case .Compare:
		emf_discard(em_lower(n.a))
		pairs := list_get(n.b)
		for k := 1; k < len(pairs); k += 2 {
			emf_discard(em_lower(pairs[k]))
		}
	case .Subscript:
		emf_discard(em_lower(n.a))
		emf_index_operands(n.b)
	case .Attribute:
		obj := nodes[n.a]
		if obj.kind == .Call && obj.builtin == .Type {
			targs := list_get(obj.b)
			if len(targs) > 0 {
				emf_discard(em_lower(targs[0]))
			}
		} else {
			emf_discard(em_lower(n.a))
		}
	case .Call:
		args := list_get(n.b)
		if n.builtin == .None && Method(n.d) == .Call_Value {
			emf_discard(em_lower(n.a))
		} else if n.builtin == .None && n.d != 0 {
			emf_discard(em_lower(nodes[n.a].a))
		}
		for a, k in args {
			if (n.builtin == .Isinstance && k == 1 && n.d & ISA_DYN == 0) || (n.builtin == .Issubclass && n.d == 1 && k == 1) {
				continue
			}
			if nodes[a].kind == .Call && nodes[a].builtin == .Range {
				continue
			}
			if emi_is_iter(a) {
				emi_discard_iter(a)
				continue
			}
			emf_discard(em_lower(a))
		}
	case .List_Comp, .Gen_Exp:
		// the outermost iterable is not iterable: it is evaluated, then the error
		clauses := list_get(n.b)
		if len(clauses) > 0 {
			it := nodes[clauses[0]].b
			if emi_is_iter(it) {
				emi_discard_iter(it)
			} else if !(nodes[it].kind == .Call && nodes[it].builtin == .Range) {
				emf_discard(em_lower(it))
			}
		}
	case .Name:
	case .Dict_Display:
		words := list_get(n.a)
		for k := 0; k + 1 < len(words); k += 2 {
			if words[k] != 0 {
				emf_discard(em_lower(words[k]))
			}
			emf_discard(em_lower(words[k + 1]))
		}
	case .Set_Display, .List_Display, .Tuple_Display:
		for item in list_get(n.a) {
			emf_discard(em_lower(nodes[item].a if nodes[item].kind == .Starred else item))
		}
	case:
		em_internal(n.pos, "a run-time error on a construct the emitter does not know")
	}
}

// An ill-typed expression: its operands, then the error; the (never used) result is the Value None.
emf_rt_expr :: proc(i: u32) -> string {
	emf_operands(i)
	emf_rt_fail(i)
	return em_temp(TY_VALUE, "rt_val_none()")
}

emf_rt_stmt :: proc(i: u32) -> bool {
	n := nodes[i]
	#partial switch n.kind {
	case .Assign:
		targets := make([dynamic]u32, context.temp_allocator)
		append(&targets, n.a)
		if n.c != 0 {
			append(&targets, ..list_get(n.c))
		}
		target_hit := false
		for target in targets {
			target_hit = target_hit || emf_flagged(target)
		}
		if !emf_flagged(i) && !target_hit {
			return false
		}
		v := em_lower(n.b)
		vt := nodes[n.b].type
		if !target_hit {
			// the statement itself is flagged: its value, then the operands of its targets, then the error
			emf_discard(v)
			for target in targets {
				emf_target_operands(target)
			}
			emf_rt_fail(i)
			return true
		}
		if n.c != 0 && strings.has_prefix(v, "py_") {
			v = em_temp(vt, v)
		}
		for target in targets {
			if emf_flagged(target) {
				emf_target_operands(target)
				emf_rt_fail(target)
				return true
			}
			em_store_target(target, v, vt)
		}
		return true
	case .Aug_Assign:
		if !emf_flagged(i) && !emf_flagged(n.a) {
			return false
		}
		emf_target_operands(n.a)
		emf_discard(em_lower(n.b))
		emf_rt_fail(i if emf_flagged(i) else n.a)
		return true
	case .Del:
		targets := list_get(n.a)
		target_hit := false
		for target in targets {
			target_hit = target_hit || emf_flagged(target)
		}
		if !emf_flagged(i) && !target_hit {
			return false
		}
		if !target_hit {
			for target in targets {
				emf_target_operands(target)
			}
			emf_rt_fail(i)
			return true
		}
		for target in targets {
			if emf_flagged(target) {
				emf_target_operands(target)
				emf_rt_fail(target)
				return true
			}
			tn := nodes[target]
			if tn.kind == .Name {
				em_del_name(tn)
				continue
			}
			if tn.kind != .Subscript {
				em_internal(tn.pos, "del of something other than an item")
			}
			obj := em_lower(tn.a)
			idx := em_lower(tn.b)
			em_index_delete(obj, nodes[tn.a].type, idx, nodes[tn.b].type)
		}
		return true
	case .For:
		// the iterable is not iterable: it is evaluated, the body never runs
		if !emf_flagged(i) {
			return false
		}
		it := nodes[n.b]
		if emi_is_iter(n.b) {
			emi_discard_iter(n.b)
		} else if !(it.kind == .Call && it.builtin == .Range) {
			emf_discard(em_lower(n.b))
		}
		emf_rt_fail(i)
		return true
	}
	return false
}

em_internal :: proc(pos: u32, what: string) -> ! {
	fatal(pos, "internal error in the emitter: %s", what)
}

EM_INDENT_SPACES :: "                                                                "

em_write_indent :: proc() {
	indent := EM_INDENT_SPACES
	spaces := em_ind * 4
	for spaces >= len(indent) {
		strings.write_string(&em_out, indent)
		spaces -= len(indent)
	}
	if spaces > 0 {
		strings.write_string(&em_out, indent[:spaces])
	}
}

// One indented line made of the parts. No parts: an empty line.
em_ln :: proc(parts: ..string) {
	if len(parts) > 0 {
		em_write_indent()
	}
	for part in parts {
		strings.write_string(&em_out, part)
	}
	strings.write_byte(&em_out, '\n')
}

// Fast temp-allocated string concatenation with one decimal integer (avoids fmt.tprintf overhead in hot loops).
em_fmt_int :: proc(prefix: string, n: int, suffix: string = "") -> string {
	num_buf: [24]u8
	num := strconv.write_int(num_buf[:], i64(n), 10)
	if len(suffix) == 0 {
		return strings.concatenate({prefix, num}, context.temp_allocator)
	}
	return strings.concatenate({prefix, num, suffix}, context.temp_allocator)
}

// ---------------------------------------------------------------------------
// Types and small text helpers
// ---------------------------------------------------------------------------

// The C type of a static type. A pointer type ends in `*` (see em_cdecl).
em_c_type :: proc(t: Type_Id) -> string {
	#partial switch types[t].kind {
	case .None:
		return "rt_none"
	case .Bool:
		return "rt_bool"
	case .Int:
		return "rt_pint"
	case .Float:
		return "rt_float"
	case .Str:
		return "rt_str"
	case .Num:
		return "rt_num"
	case .Value:
		return "rt_val"
	case .List:
		return "rt_list *"
	case .Dict:
		return "rt_dict *"
	case .Tuple:
		return "rt_tuple *"
	case .Instance:
		return fmt.tprintf("struct cls_%s *", intern_get(classes[types[t].a].name))
	case .Class_Obj:
		return "rt_class *"
	}
	em_internal(0, "a value without a plain type")
}

// A C declaration of `name` with the C type `ctype`: `rt_int x`, `rt_list *x`.
em_cdecl :: proc(ctype: string, name: string) -> string {
	if strings.has_suffix(ctype, "*") {
		return strings.concatenate({ctype, name}, context.temp_allocator)
	}
	return strings.concatenate({ctype, " ", name}, context.temp_allocator)
}

// A static type whose C type is rt_val: Value, and every Num.
em_is_val :: proc(t: Type_Id) -> bool {
	k := types[t].kind
	return k == .Value || k == .Num
}

// Operands of these static types make an operator dynamic (the checker's ck_is_dyn).
em_is_dyn :: proc(t: Type_Id) -> bool {
	#partial switch types[t].kind {
	case .Value, .List, .Dict, .Tuple, .Instance, .Class_Obj:
		return true
	}
	return false
}

// int, bool, or a Num without the float tag: usable as an index or a count.
em_is_intlike :: proc(t: Type_Id) -> bool {
	#partial switch types[t].kind {
	case .Int, .Bool:
		return true
	case .Num:
		mask := types[t].a
		return mask != 0 && mask & NUM_FLOAT == 0
	}
	return false
}

// A C rt_int expression for an int-like atom (proven in [INT64_MIN, INT64_MAX] when TY_INT).
em_i64_val :: proc(v: string, t: Type_Id) -> string {
	if types[t].kind == .Bool {
		return fmt.tprintf("((rt_int)%s)", v)
	}
	if strings.has_prefix(v, "rt_pi(") && strings.has_suffix(v, ")") {
		return fmt.tprintf("(%s)", v[6:len(v) - 1])
	}
	if types[t].kind == .Int {
		return fmt.tprintf("(%s).i", v)
	}
	return fmt.tprintf("rt_val_i64(%s)", v)
}

em_int_from :: proc(v: string, t: Type_Id, r := IR_TOP) -> string {
	#partial switch types[t].kind {
	case .Int:
		if ir_is_i64(r) {
			return em_i64_val(v, t)
		}
		return fmt.tprintf("rt_idx(%s)", v) // beyond int64: IndexError, as CPython's "cannot fit 'int' into an index-sized integer"
	case .Bool:
		return fmt.tprintf("((rt_int)%s)", v)
	case .Num:
		return fmt.tprintf("rt_num_to_int(%s)", v)
	case .Value:
		return fmt.tprintf("(rt_val_is_bool(%s) ? rt_val_i48(%s) : rt_val_as_int(%s))", v, v, v)
	}
	em_internal(0, "an index or count that is not an int")
}

em_zero :: proc(t: Type_Id) -> string {
	#partial switch types[t].kind {
	case .None:
		return "RT_NONE"
	case .Bool:
		return "false"
	case .Int:
		return "{ 0, NULL }"
	case .Float:
		return "0.0"
	case .Str:
		return "{ 0, 0 }"
	case .Num:
		return "{ 0 }"
	case .Value:
		return "{ RT_VAL_NONE_BITS }"
	case .List, .Dict, .Tuple, .Instance, .Class_Obj:
		return "NULL"
	}
	em_internal(0, "a value without a plain type")
}

em_is_temp :: proc(s: string) -> bool {
	return (len(s) >= 2 && s[0] == 't' && s[1] >= '0' && s[1] <= '9') || strings.has_prefix(s, "fr->gx")
}

em_is_simple :: proc(s: string) -> bool {
	if len(s) == 0 {
		return false
	}
	for c in transmute([]u8)s {
		if !(c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
			return false
		}
	}
	return true
}

// "(a < b)" -> "a < b" when the first parenthesis closes at the end.
em_strip :: proc(s: string) -> string {
	if len(s) < 2 || s[0] != '(' || s[len(s) - 1] != ')' {
		return s
	}
	depth := 0
	in_str := false
	for k := 0; k < len(s); k += 1 {
		c := s[k]
		if in_str {
			if c == '\\' {
				k += 1
			} else if c == '"' {
				in_str = false
			}
			continue
		}
		switch c {
		case '"':
			in_str = true
		case '(':
			depth += 1
		case ')':
			depth -= 1
			if depth == 0 && k != len(s) - 1 {
				return s
			}
		}
	}
	return s[1:len(s) - 1]
}

em_negate :: proc(c: string) -> string {
	s := em_strip(c)
	if em_is_simple(s) {
		return fmt.tprintf("!%s", s)
	}
	return fmt.tprintf("!(%s)", s)
}

em_int_lit :: proc(v: i64) -> string {
	if v == min(i64) {
		return "rt_pi(-9223372036854775807LL - 1)"
	}
	if v < 0 {
		return fmt.tprintf("rt_pi(-%dLL)", -v)
	}
	return fmt.tprintf("rt_pi(%dLL)", v)
}

// Shortest digits that round-trip, always with '.' or 'e' so the C literal is a double.
em_float_lit :: proc(pos: u32, f: f64) -> string {
	bits := transmute(u64)f
	neg := bits >> 63 != 0
	if (bits >> 52) & 0x7ff == 0x7ff {
		em_internal(pos, "a float constant that is not finite")
	}
	if bits << 1 == 0 {
		return "(-0.0)" if neg else "0.0"
	}
	buf: [64]byte
	s := strconv.write_float(buf[:], abs(f), 'e', -1, 64, {})
	e := strings.index_byte(s, 'e')
	if e < 0 {
		em_internal(pos, "unexpected float formatting")
	}
	mant := s[:e]
	if strings.index_byte(mant, '.') < 0 {
		mant = fmt.tprintf("%s.0", mant)
	}
	text := fmt.tprintf("%s%s", mant, s[e:])
	if neg {
		return fmt.tprintf("(-%s)", text)
	}
	return text
}

// RT_STR("...") with every byte but printable ASCII (and `"`, `\`, `?`) as a 3-digit octal escape.
// A constant of more than 3000 bytes is cut at code point boundaries into chunks joined by rt_str_concat: ISO C requires only
// 4095 bytes of a string literal and -pedantic-errors -Woverlength-strings rejects a longer one (heapq's module docstring).
em_str_lit :: proc(id: u32) -> string {
	return em_str_lit_text(intern_get(id))
}

em_str_lit_text :: proc(text: string) -> string {
	chunks: [dynamic]string
	chunks.allocator = context.temp_allocator
	sb: strings.Builder
	strings.builder_init(&sb, context.temp_allocator)
	strings.write_string(&sb, "RT_STR(\"")
	nbytes := 0
	for k in 0 ..< len(text) {
		c := text[k]
		if nbytes >= 3000 && (c & 0xC0) != 0x80 {
			strings.write_string(&sb, "\")")
			append(&chunks, strings.to_string(sb))
			strings.builder_reset(&sb)
			sb = {}
			strings.builder_init(&sb, context.temp_allocator)
			strings.write_string(&sb, "RT_STR(\"")
			nbytes = 0
		}
		nbytes += 1
		em_write_c_byte(&sb, c)
	}
	strings.write_string(&sb, "\")")
	append(&chunks, strings.to_string(sb))
	if len(chunks) == 1 {
		return chunks[0]
	}
	res := chunks[len(chunks) - 1]
	for k := len(chunks) - 2; k >= 0; k -= 1 {
		res = fmt.tprintf("rt_str_concat(%s, %s)", chunks[k], res)
	}
	return res
}

// Whether the `+` whose lowered left operand is l appends: `x += v`, or a `+` of the chain that starts at x in `x = x + a + b`.
// rt_str_append gives the same value as rt_str_concat, so choosing wrongly costs speed, never correctness.
em_appending :: proc(l: string) -> bool {
	return em_append_aug || (em_append_target != "" && (l == em_append_target || l == em_append_last))
}

// The C name of x for `x = x + a + ...` when x is a plain name and the chain of `+` starts at x itself; "" for anything else.
em_append_pattern :: proc(n: Node) -> string {
	if n.c != 0 || nodes[n.a].kind != .Name {
		return ""
	}
	x := n.b
	for nodes[x].kind == .Binary && nodes[x].op == .Add {
		x = nodes[x].a
	}
	if x == n.b || nodes[x].kind != .Name {
		return ""
	}
	name := em_name(nodes[n.a])
	if em_name(nodes[x]) != name {
		return ""
	}
	return name
}

// A temp declared at this point in the current block.
em_temp_c :: proc(ctype: string, expr: string) -> string {
	em_tmp += 1
	if em_gen.active && em_gen.frame_temps {
		field := emg_field(ctype)
		if strings.has_prefix(expr, "{") {
			em_ln(field, " = (", ctype, ")", expr, ";")
		} else {
			em_ln(field, " = ", expr, ";")
		}
		return field
	}
	name := em_fmt_int("t", em_tmp)
	// an iterator is passed by address, so it lives in memory and needs no volatile
	sep := "" if len(ctype) > 0 && ctype[len(ctype) - 1] == '*' else " "
	if em_vol_temps && ctype != "rt_iter" {
		em_ln(ctype, sep, "volatile ", name, " = ", expr, ";")
	} else {
		em_ln(ctype, sep, name, " = ", expr, ";")
	}
	if em_tmp > EM_INLINE_INT_TEMPS && em_tmp % 64 == 0 {
		// a very long run of calls with no branch is one basic block, and the C compiler's instruction selection takes time that grows with
		// the square of its size (8000 `x + x` terms: 7.7 s, against 0.7 s with a branch every 64 temps). The branch is never taken.
		em_ln("if (rt_blk) { rt_blk = 0; }")
	}
	return name
}

em_temp :: proc(t: Type_Id, expr: string) -> string {
	return em_temp_c(em_c_type(t), expr)
}

// Operand conversions: an int or bool as an rt_pint expression (a bool is converted to a plain int), an int/bool as a double.
em_as_int :: proc(v: string, t: Type_Id) -> string {
	if types[t].kind == .Bool {
		return fmt.tprintf("rt_pi((rt_int)%s)", v)
	}
	return v
}

// A bool operand as a C rt_int (the operations on two bools that stay bools).
em_as_i64 :: proc(v: string, t: Type_Id) -> string {
	return fmt.tprintf("((rt_int)%s)", v)
}

// A repeat count (`s * n`, `[x] * n`): beyond int64 is an OverflowError, "cannot fit 'int' into an index-sized integer".
em_count_from :: proc(v: string, t: Type_Id) -> string {
	if types[t].kind == .Int {
		return fmt.tprintf("rt_icount(%s)", v)
	}
	if types[t].kind == .Value {
		return fmt.tprintf("rt_val_count(%s)", v)
	}
	return em_int_from(v, t)
}

em_as_float :: proc(v: string, t: Type_Id) -> string {
	#partial switch types[t].kind {
	case .Float:
		return v
	case .Int:
		return fmt.tprintf("rt_ito_float(%s)", v) // OverflowError: int too large to convert to float
	}
	return fmt.tprintf("((rt_float)%s)", v)
}

em_truth :: proc(v: string, t: Type_Id, r := IR_TOP) -> string {
	#partial switch types[t].kind {
	case .Bool:
		return v
	case .Int:
		if ir_is_i64(r) {
			return fmt.tprintf("(%s != 0)", em_i64_val(v, t))
		}
		return fmt.tprintf("rt_itruth(%s)", v)
	case .Float:
		return fmt.tprintf("(%s != 0.0)", v)
	case .Str:
		return fmt.tprintf("(%s.len != 0)", v)
	case .Num:
		return fmt.tprintf("rt_num_truthy(%s)", v)
	case .Value:
		return fmt.tprintf("%s(%s)", "rt_val_truthy" if em_tmp >= EM_INLINE_INT_TEMPS else "rt_vtruthy", v)
	case .List, .Dict, .Tuple:
		return fmt.tprintf("(%s->len != 0)", v)
	case .Instance:
		return "true"
	case .None:
		return "false"
	}
	em_internal(0, "truth of a value without a type")
}

em_to_num :: proc(v: string, t: Type_Id) -> string {
	#partial switch types[t].kind {
	case .Num:
		return v
	case .Int:
		if strings.has_prefix(v, "rt_pi(") && strings.has_suffix(v, ")") {
			return fmt.tprintf("rt_num_int(%s)", v[6:len(v) - 1])
		}
		return fmt.tprintf("rt_pint_to_val(%s)", v)
	case .Float:
		return fmt.tprintf("rt_num_float(%s)", v)
	case .Bool:
		return fmt.tprintf("rt_num_bool(%s)", v)
	case .None, .Str, .Invalid, .Func:
		em_internal(0, "a non-numeric operand where a number was expected")
	}
	return v
}

// Box an atom of static type t into a Value expression (Num and Value need no code).
em_box :: proc(v: string, t: Type_Id) -> string {
	#partial switch types[t].kind {
	case .Value, .Num:
		return v
	case .Int:
		if strings.has_prefix(v, "rt_pi(") && strings.has_suffix(v, ")") {
			return fmt.tprintf("rt_val_int(%s)", v[6:len(v) - 1])
		}
		return fmt.tprintf("rt_pint_to_val(%s)", v)
	case .Float:
		return fmt.tprintf("rt_val_float(%s)", v)
	case .Bool:
		return fmt.tprintf("rt_val_bool(%s)", v)
	case .Str:
		if strings.has_prefix(v, "RT_STR(\"") && strings.has_suffix(v, "\")") {
			lit := v[7:len(v) - 1]
			if !strings.contains(lit, "RT_STR(") {
				return em_sbox_lit(lit)
			}
		}
		return fmt.tprintf("rt_val_str(%s)", v)
	case .None:
		return "rt_val_none()"
	case .List:
		return fmt.tprintf("rt_val_list(%s)", v)
	case .Dict:
		return fmt.tprintf("rt_val_dict(%s)", v)
	case .Tuple:
		return fmt.tprintf("rt_val_tuple(%s)", v)
	case .Instance:
		return fmt.tprintf("rt_val_obj(&%s->hdr)", v)
	case .Class_Obj:
		return fmt.tprintf("rt_val_class(%s)", v)
	}
	em_internal(0, "a value that cannot be boxed")
}

// Unbox a Value atom into the static type `to` with the runtime's checked unboxers.
em_unbox :: proc(v: string, to: Type_Id) -> string {
	#partial switch types[to].kind {
	case .Value:
		return v
	case .Int:
		return fmt.tprintf("rt_val_as_pint(%s)", v)
	case .Float:
		return fmt.tprintf("rt_val_as_float(%s)", v)
	case .Bool:
		return fmt.tprintf("rt_val_as_bool(%s)", v)
	case .Str:
		return fmt.tprintf("rt_val_as_str(%s)", v)
	case .None:
		return fmt.tprintf("rt_val_as_none(%s)", v)
	case .List:
		return fmt.tprintf("rt_val_as_list(%s)", v)
	case .Dict:
		return fmt.tprintf("rt_val_as_dict(%s)", v)
	case .Tuple:
		return fmt.tprintf("rt_val_as_tuple(%s)", v)
	case .Instance:
		cid := u32(types[to].a)
		seen := false
		for used in em_cast_used {
			if used == cid {
				seen = true
			}
		}
		if !seen {
			append(&em_cast_used, cid)
		}
		return fmt.tprintf("cls_%s_cast(%s)", intern_get(classes[types[to].a].name), v)
	case .Num:
		mask := types[to].a
		if mask == 0 {
			mask = NUM_INT | NUM_FLOAT
		}
		if mask == NUM_INT | NUM_FLOAT | NUM_BOOL {
			return fmt.tprintf("rt_val_as_num(%s)", v)
		}
		em_need_check_num = true
		return fmt.tprintf("em_check_num(%s, %du)", v, mask)
	}
	em_internal(0, "a Value converted to a type that has no unboxer")
}

// The conversion of an atom of static type `from` to the destination type `to`, as a C expression:
// plain -> Value boxes, Num -> Value is a no-op, Value -> plain / Num / container unboxes with a run-time tag check,
// an int/float/bool into a Num slot is wrapped (rt_num_*), equal kinds need nothing.
em_coerce :: proc(v: string, from: Type_Id, to: Type_Id, pos: u32) -> string {
	if from == to {
		return v
	}
	fk := types[from].kind
	tk := types[to].kind
	if fk == tk && (fk != .Instance || types[from].a == types[to].a) {
		return v
	}
	if tk == .Value {
		return em_box(v, from)
	}
	if tk == .Num {
		#partial switch fk {
		case .Int, .Float, .Bool:
			return em_to_num(v, from)
		case .Value:
			return em_unbox(v, to)
		}
		em_internal(pos, "a value stored in a number slot")
	}
	if fk == .Value || fk == .Num {
		return em_unbox(v, to)
	}
	em_internal(pos, "a value stored in a slot of another type")
}

em_coerce_atom :: proc(v: string, from: Type_Id, to: Type_Id, pos: u32) -> string {
	r := em_coerce(v, from, to, pos)
	// a conversion that changes a Value-typed atom is an unbox (it can fail); boxing a plain atom is pure
	if r != v && em_is_val(from) {
		return em_temp(to, r)
	}
	return r
}

// The result of an rt_num operation as the checker's expression type: an rt_num when its tag set
// has several tags, else the plain int/float/bool (the other tags cannot occur).
em_num_result :: proc(t: string, res: Type_Id) -> string {
	#partial switch types[res].kind {
	case .Int:
		return em_temp(TY_INT, fmt.tprintf("rt_val_to_pint(%s)", t))
	case .Float:
		return em_temp(TY_FLOAT, fmt.tprintf("rt_num_to_float(%s)", t))
	case .Bool:
		return em_temp(TY_BOOL, fmt.tprintf("rt_num_truthy(%s)", t))
	}
	return t
}

// The name of the "is assigned" flag of a variable: py_<name>_set (longer when a Python name clashes with it).
em_flag_name :: proc(symbol: u32) -> string {
	sym_name := symbols[symbol].name
	if cached, ok := em_flag_names[sym_name]; ok {
		return cached
	}
	name := intern_get(sym_name)
	suffix := "_set"
	for {
		candidate := fmt.tprintf("%s%s", name, suffix)
		if candidate not_in em_sym_names {
			owned := strings.clone(fmt.tprintf("py_%s", candidate), vmem.arena_allocator(&c_arena))
			em_sym_names[owned[3:]] = {}
			em_flag_names[sym_name] = owned
			return owned
		}
		suffix = fmt.tprintf("%s_", suffix)
	}
}

// Whether `val` (of static type `vt`) is provably a non-GC-heap constant, so storing it into a module global
// cannot create a root-to-GC-heap reference and needs no `rt_gc_mod_dirty*` write barrier.
em_is_non_gc_val :: proc(val: string, vt: Type_Id) -> bool {
	if vt != TY_INVALID {
		#partial switch types[vt].kind {
		case .None, .Bool, .Float:
			return true
		}
	}
	if val == "rt_val_none()" {
		return true
	}
	if strings.has_prefix(val, "rt_val_str_box(&canopy_sbox[") {
		return true
	}
	if strings.has_prefix(val, "rt_val_bool(") || strings.has_prefix(val, "rt_val_float(") || strings.has_prefix(val, "RT_STR(\"") || strings.has_prefix(val, "rt_pi(") {
		return true
	}
	if strings.has_prefix(val, "rt_val_int(") && strings.has_suffix(val, ")") && len(val) <= 25 {
		inner := val[len("rt_val_int("):len(val) - 1]
		ok := len(inner) > 0
		for k in 0 ..< len(inner) {
			c := inner[k]
			if k == 0 && c == '-' {
				continue
			}
			if (c >= '0' && c <= '9') || c == 'L' {
				continue
			}
			ok = false
			break
		}
		if ok {
			return true
		}
	}
	return false
}

// Assignment to a Name target; keeps the `py_x_set` flag of a variable that may be read unbound.
em_store :: proc(target: u32, v: string, vt: Type_Id) {
	tn := nodes[target]
	name := em_name(tn)
	nt := em_name_type(target)
	val := em_coerce(v, vt, nt, tn.pos)
	if val != name { // `x = x` would trip -Wself-assign
		em_ln(name, " = ", val, ";")
	}
	if tn.b != 0 && symbols[tn.b].needs_set_flag {
		em_ln(em_flag_name(tn.b), " = true;")
	}
	if tn.b != 0 && symbols[tn.b].kind == .Global {
		#partial switch types[nt].kind {
		case .None, .Bool, .Float:
		case:
			if !em_is_non_gc_val(val, vt) {
				em_emit_mod_dirty(split_tag_owner(name), name, nt)
			}
		}
	}
	if tn.b != 0 {
		if links, ok := em_dflt_links[tn.b]; ok {
			boxed := em_box(name, nt)
			for lk in links {
				em_ln(lk.cname, fmt.tprintf("__dflt[%d] = ", lk.slot), boxed, ";")
				em_emit_mod_dirty(split_tag_owner(lk.cname), fmt.tprintf("%s__dflt[%d]", lk.cname, lk.slot), TY_VALUE)
			}
		}
	}
}

em_unbound_check :: proc(n: Node) {
	if n.b == 0 || !symbols[n.b].needs_set_flag {
		return
	}
	em_ln("if (!", em_flag_name(n.b), ") {")
	em_ind += 1
	if symbols[n.b].kind == .Global {
		if n.e != 0 && n.f != 0 {
			msg := fmt.tprintf("module '%s' has no attribute '%s'", intern_get(n.e), intern_get(n.f))
			em_ln("rt_fail(\"AttributeError\", ", emf_c_lit(msg), ");")
		} else {
			em_ln("rt_unbound_global(", emf_c_lit(display_name(n.a)), ");")
		}
	} else {
		em_ln("rt_unbound(", emf_c_lit(display_name(n.a)), ");")
	}
	em_ind -= 1
	em_ln("}")
}

em_to_str :: proc(v: string, t: Type_Id) -> string {
	#partial switch types[t].kind {
	case .Int:
		return em_temp(TY_STR, fmt.tprintf("rt_pint_to_str(%s)", v))
	case .Float:
		return em_temp(TY_STR, fmt.tprintf("rt_float_to_str(%s)", v))
	case .Bool:
		return em_temp(TY_STR, fmt.tprintf("rt_bool_to_str(%s)", v))
	case .Num:
		return em_temp(TY_STR, fmt.tprintf("rt_num_to_str(%s)", v))
	case .Str:
		return v
	case .None:
		return "RT_STR(\"None\")"
	case .Value, .List, .Dict, .Tuple, .Instance:
		return em_temp(TY_STR, fmt.tprintf("rt_val_to_str(%s)", em_box(v, t)))
	}
	em_internal(0, "str() of a value without a type")
}

em_name :: proc(n: Node) -> string {
	if n.a == u32(Name_Id.Dunder_Name) {
		return "RT_STR(\"__main__\")"
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && symbols[n.b].builtin == .Math_Const {
		return em_temp(TY_FLOAT, fmt.tprintf("rt_math_const(%d)", symbols[n.b].node))
	}
	if n.b != 0 && symbols[n.b].kind == .Comp_Var {
		// a comprehension variable is a C local of its own, declared where its loop starts
		return fmt.tprintf("c%d_%s", ld_local_pos(nodes[symbols[n.b].node].pos), intern_get(n.a))
	}
	return fmt.tprintf("py_%s", intern_get(n.a))
}

// Type of a Name used as an assignment target.
em_name_type :: proc(i: u32) -> Type_Id {
	n := nodes[i]
	if n.b != 0 && symbols[n.b].type != TY_INVALID {
		return symbols[n.b].type
	}
	return n.type
}

// ---------------------------------------------------------------------------
// Functions
// ---------------------------------------------------------------------------

em_signature :: proc(fn: u32, cname := "") -> string {
	n := nodes[fn]
	ft := types[n.type]
	sb: strings.Builder
	strings.builder_init(&sb, context.temp_allocator)
	fname := cname if cname != "" else fmt.tprintf("py_%s", intern_get(n.a))
	if types[ft.a].kind == .None {
		strings.write_string(&sb, "void ")
		strings.write_string(&sb, fname)
	} else {
		strings.write_string(&sb, em_cdecl(em_c_type(ft.a), fname))
	}
	strings.write_byte(&sb, '(')
	params := list_get(n.b)
	ptypes := list_get(ft.b)
	if len(params) == 0 {
		strings.write_string(&sb, "void")
	}
	for k in 0 ..< len(params) / 3 {
		if k > 0 {
			strings.write_string(&sb, ", ")
		}
		strings.write_string(&sb, em_cdecl(em_c_type(ptypes[k]), fmt.tprintf("%spy_%s", "volatile " if em_sig_volatile else "", intern_get(params[3 * k]))))
	}
	strings.write_byte(&sb, ')')
	return strings.to_string(sb)
}

// Conservative allowlist proving a function body cannot re-enter Python code (directly, via dunders,
// descriptors, iterators, or calls) and cannot overflow the C stack or delay MT GC safepoints.
em_leaf_prim_type :: proc(t: Type_Id) -> bool {
	if t == TY_INVALID {
		return false
	}
	#partial switch types[t].kind {
	case .None, .Bool, .Int, .Float, .Str, .Num:
		return true
	}
	return false
}

em_leaf_truthy_type :: proc(t: Type_Id) -> bool {
	if em_leaf_prim_type(t) {
		return true
	}
	if t == TY_INVALID {
		return false
	}
	#partial switch types[t].kind {
	case .List, .Dict, .Tuple:
		return true
	}
	return false
}

em_leaf_target :: proc(id: u32) -> bool {
	nd := nodes[id]
	#partial switch nd.kind {
	case .Name:
		return !(.Cls_Ns_Lookup in nd.flags) && nd.d != ATTR_MOD_GLOBAL
	case .Tuple_Display, .List_Display:
		for item in list_get(nd.a) {
			if !em_leaf_target(item) {
				return false
			}
		}
		return true
	case .Attribute:
		return nd.d == ATTR_FIELD && em_is_leaf_node(nd.a)
	}
	return false
}

em_is_leaf_node :: proc(id: u32) -> bool {
	if id == 0 {
		return true
	}
	nd := nodes[id]
	#partial switch nd.kind {
	case .Pass, .Break, .Continue, .Import, .Import_From,
	     .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit:
		return true
	case .Name:
		return !(.Cls_Ns_Lookup in nd.flags) && nd.d != ATTR_MOD_GLOBAL
	case .Expr_Stmt:
		return em_is_leaf_node(nd.a)
	case .Return:
		return nd.a == 0 || em_is_leaf_node(nd.a)
	case .Assign:
		if !em_leaf_target(nd.a) || !em_is_leaf_node(nd.b) {
			return false
		}
		if nd.c != 0 {
			for t in list_get(nd.c) {
				if !em_leaf_target(t) {
					return false
				}
			}
		}
		return true
	case .Ann_Assign:
		return em_leaf_target(nd.a) && (nd.c == 0 || em_is_leaf_node(nd.c))
	case .Unary:
		if !em_is_leaf_node(nd.a) {
			return false
		}
		if nd.op == .Not {
			return em_leaf_truthy_type(nodes[nd.a].type)
		}
		return em_leaf_prim_type(nodes[nd.a].type) && types[nodes[nd.a].type].kind != .Str
	case .Binary:
		return em_leaf_prim_type(nodes[nd.a].type) && em_leaf_prim_type(nodes[nd.b].type) &&
			em_is_leaf_node(nd.a) && em_is_leaf_node(nd.b)
	case .Bool_Op:
		return em_leaf_truthy_type(nodes[nd.a].type) && em_leaf_truthy_type(nodes[nd.b].type) &&
			em_is_leaf_node(nd.a) && em_is_leaf_node(nd.b)
	case .Compare:
		if !em_is_leaf_node(nd.a) {
			return false
		}
		pairs := list_get(nd.b)
		lhs_t := nodes[nd.a].type
		for k := 0; k < len(pairs); k += 2 {
			op := Op(pairs[k])
			rhs := pairs[k + 1]
			if !em_is_leaf_node(rhs) {
				return false
			}
			if op != .Is && op != .Is_Not {
				if !em_leaf_prim_type(lhs_t) || !em_leaf_prim_type(nodes[rhs].type) {
					return false
				}
			}
			lhs_t = nodes[rhs].type
		}
		return true
	case .If_Exp:
		return em_leaf_truthy_type(nodes[nd.a].type) &&
			em_is_leaf_node(nd.a) && em_is_leaf_node(nd.b) && em_is_leaf_node(nd.c)
	case .If:
		if !em_leaf_truthy_type(nodes[nd.a].type) || !em_is_leaf_node(nd.a) {
			return false
		}
		for s in list_get(nd.b) {
			if !em_is_leaf_node(s) {
				return false
			}
		}
		for s in list_get(nd.c) {
			if !em_is_leaf_node(s) {
				return false
			}
		}
		return true
	case .While:
		if native_thread_used || nd.c != 0 || !em_leaf_truthy_type(nodes[nd.a].type) || !em_is_leaf_node(nd.a) {
			return false
		}
		for s in list_get(nd.b) {
			if !em_is_leaf_node(s) {
				return false
			}
		}
		return true
	case .List_Display, .Tuple_Display:
		for item in list_get(nd.a) {
			if nodes[item].kind == .Starred || !em_is_leaf_node(item) {
				return false
			}
		}
		return true
	case .Dict_Display:
		words := list_get(nd.a)
		for k := 0; k < len(words); k += 2 {
			if is_dict_unpack_key(words[k]) {
				return false
			}
			if !em_leaf_prim_type(nodes[words[k]].type) {
				return false
			}
			if !em_is_leaf_node(words[k]) || !em_is_leaf_node(words[k + 1]) {
				return false
			}
		}
		return true
	case .Attribute:
		return nd.d == ATTR_FIELD && em_is_leaf_node(nd.a)
	case .Subscript:
		if !em_is_leaf_node(nd.a) || !em_is_leaf_node(nd.b) {
			return false
		}
		ot := nodes[nd.a].type
		it := nodes[nd.b].type
		if ot == TY_INVALID || it == TY_INVALID {
			return false
		}
		#partial switch types[ot].kind {
		case .Str, .List, .Tuple:
			return types[it].kind == .Int || types[it].kind == .Bool
		case .Dict:
			return em_leaf_prim_type(it)
		}
		return false
	case .Raise:
		if nd.b != 0 {
			return false
		}
		if nd.a == 0 {
			return true
		}
		rn := nodes[nd.a]
		return rn.kind == .Name && rn.b != 0 && symbols[rn.b].kind == .Builtin && symbols[rn.b].builtin == .Exc_Class
	case .Call:
		if .Bad_Arity in nd.flags || nd.c != 0 {
			return false
		}
		args := list_get(nd.b)
		for a in args {
			if nodes[a].kind == .Starred || !em_is_leaf_node(a) {
				return false
			}
		}
		#partial switch nd.builtin {
		case .Len:
			if len(args) != 1 || nodes[args[0]].type == TY_INVALID {
				return false
			}
			#partial switch types[nodes[args[0]].type].kind {
			case .Str, .List, .Dict, .Tuple:
				return true
			}
		case .Abs:
			if len(args) == 1 && em_leaf_prim_type(nodes[args[0]].type) && types[nodes[args[0]].type].kind != .Str {
				return true
			}
		case .Bool:
			if len(args) == 0 || (len(args) == 1 && em_leaf_truthy_type(nodes[args[0]].type)) {
				return true
			}
		case .Ord:
			if len(args) == 1 && nodes[args[0]].type != TY_INVALID && types[nodes[args[0]].type].kind == .Str {
				return true
			}
		case .Chr:
			if len(args) == 1 && nodes[args[0]].type != TY_INVALID && (types[nodes[args[0]].type].kind == .Int || types[nodes[args[0]].type].kind == .Bool) {
				return true
			}
		}
		return false
	}
	return false
}

em_is_leaf_func :: proc(fn: u32) -> bool {
	n := nodes[fn]
	if .Generator in n.flags || .Coroutine in n.flags || .Async_Gen in n.flags {
		return false
	}
	if em_has_try(n.c) {
		return false
	}
	if locals, ok := em_func_locals[fn]; ok && len(locals) > 32 {
		return false
	}
	for s in list_get(n.c) {
		if !em_is_leaf_node(s) {
			return false
		}
	}
	return true
}

em_func_mod_name :: proc(fn: u32) -> string {
	if source_is_combined && len(source_units) > 0 {
		mi := unit_of_pos(nodes[fn].pos)
		if mi > 0 && mi < len(ld_modules) {
			return ld_shown_name(mi)
		}
	}
	return "__main__"
}

em_function :: proc(fn: u32, cname := "") {
	if .Generator in nodes[fn].flags {
		emg_function(fn, cname)
		return
	}
	n := nodes[fn]
	ft := types[n.type]
	em_tmp = 0
	em_ret = ft.a
	em_cur_func = fn
	em_sig_volatile = em_has_try(n.c)
	em_vol_temps = em_sig_volatile
	em_cur_func_leaf = em_is_leaf_func(fn)
	em_ln(em_signature(fn, cname), " {")
	vol := "volatile " if em_sig_volatile else ""
	em_sig_volatile = false
	em_ind = 1
	if !em_cur_func_leaf {
		em_ln("rt_enter();")
		if em_use_mod_frames {
			em_ln("rt_mod_frame_push(", emf_c_lit(em_func_mod_name(fn)), ");")
		}
	}
	params := list_get(n.b)
	em_cbody_ns_sym = 0
	for p_idx in 0 ..< len(params) / 3 {
		if strings.has_prefix(intern_get(params[3 * p_idx]), "__canopy_ns") {
			em_cbody_ns_sym = params[3 * p_idx + 2]
			break
		}
	}
	declared := make([dynamic]u32, context.temp_allocator)
	for k in 0 ..< len(params) / 3 {
		append(&declared, params[3 * k])
		em_ln("(void)py_", intern_get(params[3 * k]), ";")
		psym := params[3 * k + 2]
		if psym != 0 && symbols[psym].needs_set_flag {
			flag := em_flag_name(psym)
			em_ln(vol, "rt_bool ", flag, " = true;")
			em_ln("(void)", flag, ";")
		}
	}
	if locals, ok := em_func_locals[fn]; ok {
		for lid in locals {
			lsym := symbols[lid]
			seen := false
			for id in declared {
				if id == lsym.name {
					seen = true
				}
			}
			if seen {
				continue
			}
			append(&declared, lsym.name)
			name := intern_get(lsym.name)
			em_ln(em_cdecl(em_c_type(lsym.type), fmt.tprintf("%spy_%s", vol, name)), " = ", em_zero(lsym.type), ";")
			em_ln("(void)py_", name, ";")
			if lsym.needs_set_flag {
				flag := em_flag_name(lid)
				em_ln(vol, "rt_bool ", flag, " = false;")
				em_ln("(void)", flag, ";")
			}
		}
	}
	em_block(n.c)
	em_cur_func = 0
	em_cbody_ns_sym = 0
	em_vol_temps = false
	#partial switch types[ft.a].kind {
	case .None:
		if !em_cur_func_leaf {
			if em_use_mod_frames {
				em_ln("rt_mod_frame_pop();")
			}
			em_ln("rt_leave();")
		}
	case .Value:
		// a function returning a Value may fall off its end: that returns None
		if !em_cur_func_leaf {
			if em_use_mod_frames {
				em_ln("rt_mod_frame_pop();")
			}
			em_ln("rt_leave();")
		}
		em_ln("return rt_val_none();")
	case:
		em_ln("rt_unreachable();")
	}
	em_cur_func_leaf = false
	em_ind = 0
	em_ln("}")
	em_ln()
}

@(thread_local) em_cbody_ns_sym: u32

Em_Dflt_Link :: struct {
	cname: string,
	slot:  int,
}
em_dflt_links: map[u32][dynamic]Em_Dflt_Link

em_name_plain_type :: proc(n: Node) -> Type_Id {
	if n.b == 0 {
		return n.type
	}
	s := symbols[n.b]
	#partial switch s.kind {
	case .Global, .Local, .Param, .Comp_Var:
		return s.type
	case .Builtin:
		if s.builtin == .Math_Const {
			return TY_FLOAT
		}
		return TY_VALUE
	}
	return TY_VALUE
}

em_exc_cname :: proc(name: string) -> string {
	if name == "IOError" || name == "EnvironmentError" {
		return "OSError"
	}
	return name
}

em_lower_name_plain :: proc(n: Node) -> string {
	if n.d == ATTR_NATIVE && n.b == 0 {
		mod_name := intern_get(n.c)
		em_use_native_mod(mod_name)
		if mod_name == "sys" || mod_name == "builtins" {
			em_use_native_mod("_io")
		}
		if mod_name == "builtins" {
			em_use_native_mod("_eval")
		}
		return em_temp(TY_VALUE, fmt.tprintf("rt_native_module(%s)", emf_c_lit(mod_name)))
	}
	if n.d == ATTR_MOD_GLOBAL && n.b == 0 {
		return em_temp(TY_VALUE, fmt.tprintf("rt_mod_global_get(%s, %s)", emf_c_lit(intern_get(n.c)), emf_c_lit(intern_get(n.a))))
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && symbols[n.b].builtin == .Exc_Class {
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_class(&rt_exc_%s)", em_exc_cname(intern_get(n.a))))
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && symbols[n.b].builtin == .Not_Implemented {
		return em_temp(TY_VALUE, "rt_not_implemented()")
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && symbols[n.b].builtin == .Ellipsis {
		return em_temp(TY_VALUE, "rt_ellipsis()")
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && symbols[n.b].builtin == .Open {
		em_use_native_mod("_io")
		return em_temp(TY_VALUE, "rt_io_open_val()")
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && symbols[n.b].builtin == .Zip {
		return em_temp(TY_VALUE, "rt_zip_val()")
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && symbols[n.b].builtin == .Min {
		return em_temp(TY_VALUE, "rt_min_val()")
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && symbols[n.b].builtin == .Max {
		return em_temp(TY_VALUE, "rt_max_val()")
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && symbols[n.b].builtin == .Misc_Fn {
		mname := intern_get(n.a)
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_func(rt_builtin_func_new(rt_f3_%s, %s))", mname, emf_c_lit(mname)))
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && symbols[n.b].builtin == .Eval {
		em_use_native_mod("_eval")
		return em_temp(TY_VALUE, "rt_eval_fn_val()")
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && symbols[n.b].builtin == .Exec {
		em_use_native_mod("_eval")
		return em_temp(TY_VALUE, "rt_exec_fn_val()")
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && symbols[n.b].builtin == .Compile {
		em_use_native_mod("_eval")
		return em_temp(TY_VALUE, "rt_compile_fn_val()")
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && symbols[n.b].builtin == .Dunder_Import {
		em_use_native_mod("_eval")
		return em_temp(TY_VALUE, "rt_builtin_import_val()")
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && symbols[n.b].builtin == .Cls_Prepare {
		return em_temp(TY_VALUE, "rt_cls_prepare_fn()")
	}
	if n.b != 0 && symbols[n.b].kind == .Builtin && ck_type_class_name(n.a) != "" {
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_class(&rt_type_%s)", ck_type_class_name(n.a)))
	}
	if n.b != 0 && symbols[n.b].kind == .Class {
		if n.type == TY_VALUE {
			return em_temp(TY_VALUE, fmt.tprintf("rt_val_class(&cls_%s_desc)", intern_get(symbols[n.b].name)))
		}
		return fmt.tprintf("(&cls_%s_desc)", intern_get(symbols[n.b].name))
	}
	if n.b != 0 && symbols[n.b].kind == .Func {
		return emf_func_value(n.b, n.pos)
	}
	if .Maybe_Unbound in n.flags {
		em_unbound_check(n)
	}
	return em_walrus_read(n)
}

// ---------------------------------------------------------------------------
// Expressions. em_lower returns an atom: a literal, a py_ name, a temp or RT_NONE.
// ---------------------------------------------------------------------------

em_lower :: proc(i: u32) -> string {
	n := nodes[i]
	if .Rt_Error in n.flags {
		return emf_rt_expr(i)
	}
	#partial switch n.kind {
	case .Int_Lit:
		if .Big_Lit in n.flags {
			return em_temp(TY_INT, fmt.tprintf("rt_big_lit(RT_STR(\"%s\"))", intern_get(n.c)))
		}
		return em_int_lit(node_i64(n))
	case .Float_Lit:
		if .Imag_Lit in n.flags {
			return em_temp(TY_COMPLEX, fmt.tprintf("rt_val_complex(0.0, %s)", em_float_lit(n.pos, node_f64(n))))
		}
		return em_float_lit(n.pos, node_f64(n))
	case .Str_Lit:
		return em_str_lit(n.a)
	case .Bool_Lit:
		return "true" if n.a != 0 else "false"
	case .None_Lit:
		return "RT_NONE"
	case .Name:
		if .Cls_Ns_Lookup in n.flags && em_cbody_ns_sym != 0 {
			key_text := intern_get(n.a)
			ns_cname := em_box(fmt.tprintf("py_%s", intern_get(symbols[em_cbody_ns_sym].name)), symbols[em_cbody_ns_sym].type)
			t := em_temp(TY_VALUE, "rt_val_none()")
			em_ln("{")
			em_ind += 1
			em_ln("rt_val _nsv = rt_val_none();")
			em_ln(fmt.tprintf("if (!rt_cls_ns_try(%s, %s, &_nsv)) {{", ns_cname, emf_c_lit(key_text)))
			em_ind += 1
			plain_node := n
			plain_node.flags -= {.Cls_Ns_Lookup}
			plain_val := em_lower_name_plain(plain_node)
			plain_ty := em_name_plain_type(plain_node)
			em_ln(fmt.tprintf("_nsv = %s;", em_box(plain_val, plain_ty)))
			em_ind -= 1
			em_ln("}")
			em_ln(fmt.tprintf("%s = _nsv;", t))
			em_ind -= 1
			em_ln("}")
			return t
		}
		return em_lower_name_plain(n)
	case .Unary:
		return em_unary(n)
	case .Binary:
		l := em_lower(n.a)
		r := em_lower(n.b)
		return em_binop(n.op, l, nodes[n.a].type, r, nodes[n.b].type, n.type, ir_range_of(n.a), ir_range_of(n.b))
	case .Bool_Op:
		return em_bool_op(i)
	case .Compare:
		return em_compare(i, false)
	case .If_Exp:
		return em_if_exp(n)
	case .Call:
		if emi_is_iter(i) && n.type == TY_VALUE {
			// enumerate / zip / reversed as a value: the loop iterator is wrapped in an iterator object
			kind := 0 if n.builtin == .Enumerate else 1 if n.builtin == .Zip else 2
			return em_temp(TY_VALUE, fmt.tprintf("rt_iter_wrap(%s, %d)", emi_source(i), kind))
		}
		return em_call(n)
	case .List_Display:
		return em_list_display(n)
	case .Tuple_Display:
		return em_tuple_display(n)
	case .Set_Display:
		return em_set_display(n, false)
	case .Dict_Display:
		return em_dict_display(n)
	case .Subscript:
		return em_subscript(n)
	case .Slice:
		a := em_box(em_lower(n.a), nodes[n.a].type) if n.a != 0 else "rt_val_none()"
		b := em_box(em_lower(n.b), nodes[n.b].type) if n.b != 0 else "rt_val_none()"
		c := em_box(em_lower(n.c), nodes[n.c].type) if n.c != 0 else "rt_val_none()"
		return em_temp(TY_VALUE, fmt.tprintf("rt_slice_new(%s, %s, %s)", a, b, c))
	case .Attribute:
		return em_attribute(n)
	case .List_Comp, .Gen_Exp:
		return em_comprehension(n)
	case .Lambda:
		return emf_lambda_value(n)
	case .Ellipsis_Lit:
		return em_temp(TY_VALUE, "rt_ellipsis()")
	case .Super:
		self := em_box(em_lower(n.b), nodes[n.b].type)
		if n.c == 0 {
			rcls := em_box(em_lower(n.a), nodes[n.a].type)
			return em_temp(TY_VALUE, fmt.tprintf("rt_super_new_v(%s, %s)", rcls, self))
		}
		return em_temp(TY_VALUE, fmt.tprintf("rt_super_new(&cls_%s_desc, %s)", emc_cls(n.c - 1), self))
	case .Walrus:
		return em_walrus(n)
	case .Invalid, .Module, .Expr_Stmt, .Assign, .Ann_Assign, .Aug_Assign, .If, .While, .For, .Break,
	     .Continue, .Pass, .Return, .Assert, .Func_Def, .Class_Def, .Del, .Import, .Import_From:
		em_internal(n.pos, "a statement used as an expression")
	}
	em_internal(n.pos, "this construct is not supported yet by the emitter")
}

// `[*a, b]`, `(*a, b)`, `{*a, b}`: the items go into a fresh list in order (a starred operand is extended in), then the list becomes the result.
em_has_star :: proc(items: []u32) -> bool {
	for item in items {
		if nodes[item].kind == .Starred {
			return true
		}
	}
	return false
}

em_star_list :: proc(items: []u32) -> string {
	l := em_temp(TY_LIST, "rt_list_new()")
	for item in items {
		if nodes[item].kind == .Starred {
			operand := nodes[item].a
			v := em_lower(operand)
			em_ln("rt_star_extend(", l, ", ", em_box(v, nodes[operand].type), ");")
		} else {
			v := em_lower(item)
			em_ln("rt_list_append(", l, ", ", em_box(v, nodes[item].type), ");")
		}
	}
	return l
}

// ---------------------------------------------------------------------------
// Containers: displays, subscripts, slices, comprehensions
// ---------------------------------------------------------------------------

// `rt_val tN[] = { a, b, ... };` and the array's name. Long initialisers are wrapped deterministically by item count.
em_array :: proc(atoms: []string) -> string {
	if len(atoms) == 0 {
		return "NULL" // C11 has no zero-length array and no empty initialiser: callers pass a count of 0 with it
	}
	em_tmp += 1
	name := em_fmt_int("t", em_tmp)
	dim := em_fmt_int("[", len(atoms), "]")
	if len(atoms) <= 4 {
		em_write_indent()
		strings.write_string(&em_out, "rt_val ")
		strings.write_string(&em_out, name)
		strings.write_string(&em_out, dim)
		strings.write_string(&em_out, " = { ")
		for atom, k in atoms {
			if k > 0 {
				strings.write_string(&em_out, ", ")
			}
			strings.write_string(&em_out, atom)
		}
		strings.write_string(&em_out, " };\n")
		return name
	}
	em_ln("rt_val ", name, dim, " = {")
	em_ind += 1
	for i := 0; i < len(atoms); i += 4 {
		em_write_indent()
		end := min(i + 4, len(atoms))
		for k in i ..< end {
			if k > i {
				strings.write_byte(&em_out, ' ')
			}
			strings.write_string(&em_out, atoms[k])
			if k < len(atoms) - 1 {
				strings.write_byte(&em_out, ',')
			}
		}
		strings.write_byte(&em_out, '\n')
	}
	em_ind -= 1
	em_ln("};")
	return name
}

// Every element is evaluated left to right, then converted to a Value (boxing is pure).
em_elements :: proc(items: []u32) -> []string {
	atoms := make([]string, len(items), context.temp_allocator)
	for item, k in items {
		atoms[k] = em_lower(item)
	}
	for item, k in items {
		atoms[k] = em_box(atoms[k], nodes[item].type)
	}
	return atoms
}

em_list_display :: proc(n: Node) -> string {
	items := list_get(n.a)
	if em_has_star(items) {
		return em_star_list(items)
	}
	if len(items) == 0 {
		return em_temp(TY_LIST, "rt_list_new()")
	}
	if len(items) >= 4 {
		if idxs, ok := em_try_sbox_indices(items); ok {
			arr := em_u32_table(idxs)
			return em_temp(TY_LIST, fmt.tprintf("rt_list_from_sbox(canopy_sbox, %s, %d)", arr, len(items)))
		}
	}
	atoms := em_elements(items)
	arr := em_array(atoms)
	return em_temp(TY_LIST, fmt.tprintf("rt_list_from(%d, %s)", len(items), arr))
}

em_tuple_display :: proc(n: Node) -> string {
	items := list_get(n.a)
	if em_has_star(items) {
		l := em_star_list(items)
		return em_temp(TY_TUPLE, fmt.tprintf("rt_tuple_from_list(%s)", l))
	}
	if len(items) == 0 {
		return em_temp(TY_TUPLE, "rt_tuple_empty()")
	}
	if len(items) >= 4 {
		if idxs, ok := em_try_sbox_indices(items); ok {
			arr := em_u32_table(idxs)
			return em_temp(TY_TUPLE, fmt.tprintf("rt_tuple_from_sbox(canopy_sbox, %s, %d)", arr, len(items)))
		}
	}
	atoms := em_elements(items)
	arr := em_array(atoms)
	return em_temp(TY_TUPLE, fmt.tprintf("rt_tuple_from(%d, %s)", len(items), arr))
}

em_dict_display :: proc(n: Node) -> string {
	words := list_get(n.a)
	count := len(words) / 2
	if count == 0 {
		return em_temp(TY_DICT, "rt_dict_new()")
	}
	unpack := false
	for k in 0 ..< count {
		if is_dict_unpack_key(words[2 * k]) {
			unpack = true
		}
	}
	if !unpack {
		if count >= 4 {
			if idxs, ok := em_try_sbox_indices(words); ok {
				arr := em_u32_table(idxs)
				return em_temp(TY_DICT, fmt.tprintf("rt_dict_from_sbox_pairs(canopy_sbox, %s, %d)", arr, count))
			}
		}
		atoms := em_elements(words)
		d := em_temp(TY_DICT, fmt.tprintf("rt_dict_new_cap(%d)", count))
		for k in 0 ..< count {
			em_ln("rt_dict_set(", d, ", ", atoms[2 * k], ", ", atoms[2 * k + 1], ");")
		}
		return d
	}
	// With `**m` entries: the plain pairs between two of them are evaluated and stored as one run (as CPython's BUILD_MAP does), and each
	// `**m` is merged into the dict right after its operand was evaluated, so the order of the operands and the stores is the source order.
	d := em_temp(TY_DICT, fmt.tprintf("rt_dict_new_cap(%d)", count))
	k := 0
	for k < count {
		if is_dict_unpack_key(words[2 * k]) {
			m := words[2 * k + 1]
			x := em_lower(m)
			em_ln("rt_dict_update_map(", d, ", ", em_box(x, nodes[m].type), ");")
			k += 1
			continue
		}
		j := k
		for j < count && !is_dict_unpack_key(words[2 * j]) {
			j += 1
		}
		atoms := em_elements(words[2 * k:2 * j])
		for i in 0 ..< j - k {
			em_ln("rt_dict_set(", d, ", ", atoms[2 * i], ", ", atoms[2 * i + 1], ");")
		}
		k = j
	}
	return d
}

// x[i]: the atom and its natural static type (str for a str receiver, else Value).
em_index_load :: proc(obj: string, ot: Type_Id, idx: string, it: Type_Id, ir := IR_TOP) -> (string, Type_Id) {
	intlike := em_is_intlike(it)
	#partial switch types[ot].kind {
	case .Str:
		if intlike {
			return em_temp(TY_STR, fmt.tprintf("rt_str_index(%s, %s)", obj, em_int_from(idx, it, ir))), TY_STR
		}
		return em_temp(TY_STR, fmt.tprintf("rt_val_as_str(rt_val_getitem(rt_val_str(%s), %s))", obj, em_box(idx, it))), TY_STR
	case .List:
		if intlike {
			return em_temp(TY_VALUE, fmt.tprintf("rt_list_get(%s, %s)", obj, em_int_from(idx, it, ir))), TY_VALUE
		}
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_getitem(rt_val_list(%s), %s)", obj, em_box(idx, it))), TY_VALUE
	case .Tuple:
		if intlike {
			return em_temp(TY_VALUE, fmt.tprintf("rt_tuple_get(%s, %s)", obj, em_int_from(idx, it, ir))), TY_VALUE
		}
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_getitem(rt_val_tuple(%s), %s)", obj, em_box(idx, it))), TY_VALUE
	case .Dict:
		return em_temp(TY_VALUE, fmt.tprintf("rt_dict_get(%s, %s)", obj, em_box(idx, it))), TY_VALUE
	case .Value, .Num:
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_getitem(%s, %s)", obj, em_box(idx, it))), TY_VALUE
	}
	em_internal(0, "subscript of a value that cannot be indexed")
}

// x[i] = v for an object of static type List, Dict or Value; v is converted to a Value.
em_index_store :: proc(obj: string, ot: Type_Id, idx: string, it: Type_Id, v: string, vt: Type_Id, ir := IR_TOP) {
	#partial switch types[ot].kind {
	case .List:
		if em_is_intlike(it) {
			if types[vt].kind == .Int {
				em_ln("rt_list_set_pint(", obj, ", ", em_int_from(idx, it, ir), ", ", v, ");")
			} else {
				em_ln("rt_list_set(", obj, ", ", em_int_from(idx, it, ir), ", ", em_box(v, vt), ");")
			}
		} else {
			em_ln("rt_val_setitem(rt_val_list(", obj, "), ", em_box(idx, it), ", ", em_box(v, vt), ");")
		}
	case .Dict:
		em_ln("rt_dict_set(", obj, ", ", em_box(idx, it), ", ", em_box(v, vt), ");")
	case .Value, .Num:
		em_ln("rt_val_setitem(", obj, ", ", em_box(idx, it), ", ", em_box(v, vt), ");")
	case:
		em_internal(0, "a subscript store into a value that cannot be assigned to")
	}
}

// del x[i]
em_index_delete :: proc(obj: string, ot: Type_Id, idx: string, it: Type_Id, ir := IR_TOP) {
	#partial switch types[ot].kind {
	case .List:
		if em_is_intlike(it) {
			em_ln("rt_list_delete(", obj, ", ", em_int_from(idx, it, ir), ");")
		} else {
			em_ln("rt_val_delitem(rt_val_list(", obj, "), ", em_box(idx, it), ");")
		}
	case .Dict:
		em_ln("rt_dict_delete(", obj, ", ", em_box(idx, it), ");")
	case .Value, .Num:
		em_ln("rt_val_delitem(", obj, ", ", em_box(idx, it), ");")
	case:
		em_internal(0, "del of an item of a value that cannot be changed")
	}
}

// x[a:b:c]. Typed parts (int, bool, Num without float) take the typed runtime path; a Value part (it may hold
// None) or a Value object goes through rt_val_slice, where a None bound is absent.
em_slice :: proc(obj: string, ot: Type_Id, sl: Node, pos: u32, res: Type_Id) -> string {
	parts := [3]u32{sl.a, sl.b, sl.c}
	vals: [3]string
	tys: [3]Type_Id
	generic := types[ot].kind != .Str && types[ot].kind != .List && types[ot].kind != .Tuple
	for p, k in parts {
		if p != 0 {
			vals[k] = em_lower(p)
			tys[k] = nodes[p].type
			if types[tys[k]].kind == .Value {
				generic = true
			}
		}
	}
	if generic {
		boxed: [3]string
		for k in 0 ..< 3 {
			boxed[k] = em_box(vals[k], tys[k]) if parts[k] != 0 else "rt_val_none()"
		}
		r := em_temp(TY_VALUE, fmt.tprintf("rt_val_slice(%s, %s, %s, %s)", em_box(obj, ot), boxed[0], boxed[1], boxed[2]))
		return em_coerce_atom(r, TY_VALUE, res, pos)
	}
	has: [3]string
	ints: [3]string
	for k in 0 ..< 3 {
		if parts[k] != 0 {
			has[k] = "true"
			ints[k] = fmt.tprintf("rt_isl(%s)", vals[k]) if types[tys[k]].kind == .Int else em_int_from(vals[k], tys[k])
		} else {
			has[k] = "false"
			ints[k] = "0"
		}
	}
	args := fmt.tprintf("%s, %s, %s, %s, %s, %s, %s", obj, has[0], ints[0], has[1], ints[1], has[2], ints[2])
	#partial switch types[ot].kind {
	case .Str:
		return em_temp(TY_STR, fmt.tprintf("rt_str_slice(%s)", args))
	case .List:
		return em_temp(TY_LIST, fmt.tprintf("rt_list_slice(%s)", args))
	case .Tuple:
		return em_temp(TY_TUPLE, fmt.tprintf("rt_tuple_slice(%s)", args))
	}
	em_internal(pos, "slice of a value that cannot be sliced")
}

em_subscript :: proc(n: Node) -> string {
	if n.c == GLOBALS_ACCESS {
		return emf_globals_load(n)
	}
	obj := em_lower(n.a)
	ot := nodes[n.a].type
	index := nodes[n.b]
	if index.kind == .Slice {
		return em_slice(obj, ot, index, n.pos, n.type)
	}
	idx := em_lower(n.b)
	v, vt := em_index_load(obj, ot, idx, index.type, ir_range_of(n.b))
	return em_coerce_atom(v, vt, n.type, n.pos)
}

// The only attribute the emitter knows: `type(x).__name__`.
em_attribute :: proc(n: Node) -> string {
	obj := nodes[n.a]
	if n.d == ATTR_MODULE_CONST {
		return em_temp(TY_FLOAT, fmt.tprintf("rt_math_const(%d)", n.e))
	}
	if n.d == ATTR_SYS_ARGV {
		return "rt_get_argv()"
	}
	if n.d == ATTR_NATIVE {
		mod_name := intern_get(n.c)
		attr_name := intern_get(n.b)
		em_use_native_mod(mod_name)
		if (mod_name == "sys" && (attr_name == "stdin" || attr_name == "stdout" || attr_name == "stderr")) ||
			(mod_name == "builtins" && attr_name == "open") {
			em_use_native_mod("_io")
		}
		if mod_name == "builtins" && (attr_name == "eval" || attr_name == "exec" || attr_name == "compile") {
			em_use_native_mod("_eval")
		}
		getter := "rt_native_import_star_name" if n.e == 2 else ("rt_native_import_name" if n.e == 1 else "rt_native_attr")
		return em_temp(TY_VALUE, fmt.tprintf("%s(%s, %s)", getter, emf_c_lit(mod_name), emf_c_lit(attr_name)))
	}
	if n.d != ATTR_NONE {
		return emc_attr_load(n)
	}
	if obj.kind != .Call || obj.builtin != .Type {
		em_internal(n.pos, "an attribute that is not type(x).__name__")
	}
	args := list_get(obj.b)
	x := em_lower(args[0])
	xt := nodes[args[0]].type
	if n.c != 0 {
		// the name is known at compile time; x was still evaluated once
		if em_is_temp(x) {
			em_ln("(void)", x, ";")
		}
		return em_str_lit(n.c)
	}
	return em_temp(TY_STR, fmt.tprintf("rt_val_type_name(%s)", em_box(x, xt)))
}

// ---------------------------------------------------------------------------
// Loops over iterables (for statements and comprehensions)
// ---------------------------------------------------------------------------

// A `for` over range(...) that is open: where its text starts in em_out, so em_loop_close can version it (see em_version_range_loop).
Em_Range_Loop :: struct {
	off:       int, // em_out offset of the `for (` line
	ind:       int, // em_ind at the `for` line (em_loop_close finds the loop by it)
	cond:      string, // the loop item as the loop first emits it: big ? big item : plain item
	big_elem:  string, // the item of a range with a bound beyond int64
	fast_elem: string, // the item of a range inside int64: a plain int the C compiler knows is RT_T_INT
	big_flag:  string, // C name of the flag that says whether a bound is beyond int64
	has_inner: bool, // another range loop opened inside this one
}

@(thread_local) em_range_loops: [dynamic]Em_Range_Loop

// Loops whose text is at most this many bytes get the two copies of em_version_range_loop; a bigger body spends so long per item that the tag test does not matter.
EM_RANGE_VERSION_MAX :: 3000

Em_Loop :: struct {
	elem:      string, // C expression of the current element
	elem_type: Type_Id, // its static type: int for a range, str for a str, else Value
}

em_range_args :: proc(call: Node) -> (start: string, stop: string, step: string) {
	args := list_get(call.b)
	start = "rt_pi(0)"
	step = "rt_pi(1)"
	switch len(args) {
	case 1:
		stop = em_range_arg(args[0])
	case 2:
		start = em_range_arg(args[0])
		stop = em_range_arg(args[1])
	case 3:
		start = em_range_arg(args[0])
		stop = em_range_arg(args[1])
		step = em_range_arg(args[2])
	case:
		em_internal(call.pos, "range() needs 1 to 3 arguments")
	}
	return
}

// One range argument as an rt_pint atom (an int of any size): an int as it is, a bool, a Value or a Num converted (TypeError for anything else).
em_range_arg :: proc(i: u32) -> string {
	v := em_lower(i)
	t := nodes[i].type
	#partial switch types[t].kind {
	case .Int:
		return v
	case .Bool:
		return em_temp_c("rt_pint", em_as_int(v, t))
	case .Num, .Value:
		return em_temp_c("rt_pint", fmt.tprintf("rt_range_arg(%s)", v))
	case:
		return em_temp_c("rt_pint", fmt.tprintf("rt_range_arg(%s)", em_box(v, t)))
	}
}

// Emit the head of a loop over the iterable node `it` and open its block (em_ind is one deeper); the caller
// emits the body and then calls em_loop_close. The iterable is evaluated once. A list loop re-reads its length
// on every step (items appended during the loop are seen, as in CPython).
em_loop_open :: proc(it: u32) -> Em_Loop {
	n := nodes[it]
	if n.kind == .Call && n.builtin == .Range {
		start, stop, step := em_range_args(n)
		rargs := list_get(n.b)
		all_i64 := true
		for ra in rargs {
			if !ir_is_i64(ir_range_of(ra)) {
				all_i64 = false
				break
			}
		}
		// the three arguments are copied here, so the body may assign the variables they came from
		em_tmp += 1
		rn := fmt.tprintf("t%d", em_tmp)
		vqual := "volatile " if em_vol_temps else ""
		if all_i64 {
			em_ln(vqual, "rt_int ", rn, "a = ", em_i64_val(start, TY_INT), ", ", rn, "b = ", em_i64_val(stop, TY_INT), ", ", rn, "c = ", em_i64_val(step, TY_INT), ";")
			em_ln(vqual, "uint64_t ", rn, "len = rt_range_len(", rn, "a, ", rn, "b, ", rn, "c);")
			em_tmp += 1
			k := fmt.tprintf("t%d", em_tmp)
			em_ln("for (", vqual, "uint64_t ", k, " = 0; ", k, " < ", rn, "len; ", k, "++) {")
			em_ind += 1
			return Em_Loop{fmt.tprintf("rt_pi(rt_range_at(%sa, %sc, %s))", rn, rn, k), TY_INT}
		}
		em_ln(vqual, "rt_pint ", rn, "a = ", start, ", ", rn, "b = ", stop, ", ", rn, "c = ", step, ";")
		em_ln(vqual, "uint64_t ", rn, "len = rt_rng_len(", rn, "a, ", rn, "b, ", rn, "c);")
		em_ln(vqual, "int ", rn, "big = !rt_pint_all_i64_3(", rn, "a, ", rn, "b, ", rn, "c);")
		em_tmp += 1
		k := fmt.tprintf("t%d", em_tmp)
		fast := fmt.tprintf("rt_pi(rt_range_at(%sa.i, %sc.i, %s))", rn, rn, k)
		big := fmt.tprintf("rt_rng_big_at(%sa, %sc, %s)", rn, rn, k)
		cond := fmt.tprintf("(%sbig ? %s : %s)", rn, big, fast)
		for i in 0 ..< len(em_range_loops) {
			em_range_loops[i].has_inner = true
		}
		append(&em_range_loops, Em_Range_Loop{len(em_out.buf), em_ind, strings.clone(cond), strings.clone(big), strings.clone(fast), strings.clone(fmt.tprintf("%sbig", rn)), false})
		em_ln("for (", vqual, "uint64_t ", k, " = 0; ", k, " < ", rn, "len; ", k, "++) {")
		em_ind += 1
		return Em_Loop{cond, TY_INT}
	}
	if emi_is_iter(it) {
		return emi_loop_open(it)
	}
	t := n.type
	v := em_set_display(n, !em_comp_iter) if n.kind == .Set_Display else em_lower(it)
	if !em_is_temp(v) {
		v = em_temp(t, v) // the loop keeps its own copy: the body may assign the variable
	}
	#partial switch types[t].kind {
	case .Str:
		em_tmp += 1
		pos := fmt.tprintf("t%d", em_tmp)
		em_ln("int64_t ", pos, " = 0;")
		em_tmp += 1
		ch := fmt.tprintf("t%d", em_tmp)
		em_ln("rt_str ", ch, " = { 0, 0 };")
		em_ln("while (rt_str_next(", v, ", &", pos, ", &", ch, ")) {")
		em_ind += 1
		return Em_Loop{ch, TY_STR}
	case .List:
		em_tmp += 1
		k := fmt.tprintf("t%d", em_tmp)
		em_ln("for (", "volatile " if em_vol_temps else "", "rt_int ", k, " = 0; ", k, " < ", v, "->len; ", k, "++) {")
		em_ind += 1
		return Em_Loop{fmt.tprintf("rt_list_item(%s, %s)", v, k), TY_VALUE}
	case .Tuple:
		em_tmp += 1
		k := fmt.tprintf("t%d", em_tmp)
		em_ln("for (", "volatile " if em_vol_temps else "", "rt_int ", k, " = 0; ", k, " < ", v, "->len; ", k, "++) {")
		em_ind += 1
		return Em_Loop{fmt.tprintf("%s->items[%s]", v, k), TY_VALUE}
	case .Dict, .Value, .Num:
		init := fmt.tprintf("rt_dict_iter(%s)", v) if types[t].kind == .Dict else fmt.tprintf("rt_val_iter(%s)", v)
		iter := em_temp_c("rt_iter", init)
		em_tmp += 1
		cur := fmt.tprintf("t%d", em_tmp)
		em_ln("rt_val ", cur, " = rt_val_none();")
		em_ln("while (rt_iter_next(&", iter, ", &", cur, ")) {")
		em_ind += 1
		return Em_Loop{cur, TY_VALUE}
	}
	em_internal(n.pos, "iteration over a value that is not iterable")
}

em_loop_close :: proc() {
	em_ind -= 1
	em_ln("}")
	if n := len(em_range_loops); n > 0 && em_range_loops[n - 1].ind == em_ind {
		em_version_range_loop(pop(&em_range_loops))
	}
}

// A range loop is first emitted once, with an item that tests whether a bound is beyond int64 on every step. That test hides from the C compiler that the
// loop variable is a plain int, which costs a tight loop about half of its speed. So a small loop with no other range loop and no label inside is written
// twice, `if (big) { loop with the big item } else { loop with the plain item }`, and a plain int64 range compiles to what it always did.
em_version_range_loop :: proc(rec: Em_Range_Loop) {
	if rec.has_inner || rec.off >= len(em_out.buf) {
		return
	}
	text := strings.clone(string(em_out.buf[rec.off:]), context.temp_allocator)
	if len(text) > EM_RANGE_VERSION_MAX || !strings.has_prefix(strings.trim_left_space(text), "for (") || !strings.contains(text, rec.cond) {
		return
	}
	rest := text
	for line in strings.split_lines_iterator(&rest) {
		t := strings.trim_space(line)
		if strings.has_suffix(t, ":;") || strings.has_suffix(t, ": ;") {
			return // a label would be defined twice
		}
	}
	big_text, _ := strings.replace_all(text, rec.cond, rec.big_elem, context.temp_allocator)
	fast_text, _ := strings.replace_all(text, rec.cond, rec.fast_elem, context.temp_allocator)
	resize(&em_out.buf, rec.off)
	em_ln("if (", rec.big_flag, ") {")
	strings.write_string(&em_out, big_text)
	em_ln("} else {")
	strings.write_string(&em_out, fast_text)
	em_ln("}")
}

// The loops of a comprehension or generator expression: one loop per `for` clause, then its variable and its conditions (`continue` when
// one is false). Returns how many loops are open; the caller emits what runs in the innermost one and closes them with em_loop_close.
em_comp_loops :: proc(n: Node) -> int {
	depth := 0
	for cl in list_get(n.b) {
		clause := nodes[cl]
		em_comp_iter = true
		lp := em_loop_open(clause.b)
		em_comp_iter = false
		depth += 1
		vt := symbols[clause.d].type
		name := fmt.tprintf("c%d_%s", ld_local_pos(nodes[symbols[clause.d].node].pos), intern_get(nodes[clause.a].a))
		em_ln(em_cdecl(em_c_type(vt), name), " = ", em_coerce(lp.elem, lp.elem_type, vt, clause.pos), ";")
		em_ln("(void)", name, ";")
		for cond in list_get(clause.c) {
			c := em_cond(cond)
			em_ln("if (", em_negate(c), ") {")
			em_ind += 1
			em_ln("continue;")
			em_ind -= 1
			em_ln("}")
		}
	}
	return depth
}

em_comprehension :: proc(n: Node) -> string {
	// `{x for ...}` (c = 1) builds a set, `{k: v for ...}` (c = 2) a dict; both are eager like a list comprehension
	is_set := n.kind == .List_Comp && n.c == 1
	is_dict := n.kind == .List_Comp && n.c == 2
	res: string
	if is_set {
		res = em_temp(TY_SET, "rt_set_empty(0)")
	} else if is_dict {
		res = em_temp(TY_DICT, "rt_dict_new()")
	} else {
		res = em_temp(TY_LIST, "rt_list_new()")
	}
	// a generator expression runs in a frame of its own in CPython (a list comprehension does not since 3.12)
	if n.kind == .Gen_Exp {
		em_ln("rt_enter();")
	}
	depth := em_comp_loops(n)
	if is_dict {
		// the key is evaluated before the value, then the pair is stored (MAP_ADD)
		atoms := em_elements(list_get(nodes[n.a].a))
		em_ln("rt_dict_set(", res, ", ", atoms[0], ", ", atoms[1], ");")
	} else {
		elem := em_lower(n.a)
		if is_set {
			em_ln("rt_set_add(rt_val_set_ptr(", res, "), ", em_box(elem, nodes[n.a].type), ");")
		} else {
			et := nodes[n.a].type
			if et == TY_INT && ir_is_i64(ir_range_of(n.a)) {
				em_ln("rt_list_append_i64(", res, ", ", em_i64_val(elem, TY_INT), ");")
			} else if et == TY_INT {
				em_ln("rt_list_append_pint(", res, ", ", elem, ");")
			} else {
				em_ln("rt_list_append(", res, ", ", em_box(elem, et), ");")
			}
		}
	}
	for _ in 0 ..< depth {
		em_loop_close()
	}
	if n.kind == .Gen_Exp {
		em_ln("rt_leave();")
	}
	return res
}

// `{a, b, ...}`. CPython folds a display of three or more constants into a frozenset constant that is merged into
// a new set (set_update_internal of a frozenset: the elements are inserted in the frozenset's table order);
// any other display adds its elements one by one. Where the display is iterated (`for x in {1, 2, 3}`) the
// constant is the frozenset itself, which was built one by one, so `iterated` selects the one-by-one path.
em_set_const_elem :: proc(i: u32) -> bool {
	n := nodes[i]
	#partial switch n.kind {
	case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit:
		return true
	case .Unary:
		return n.op == .Neg && (nodes[n.a].kind == .Int_Lit || nodes[n.a].kind == .Float_Lit)
	case .Tuple_Display:
		for item in list_get(n.a) {
			if !em_set_const_elem(item) {
				return false
			}
		}
		return true
	}
	return false
}

em_set_display :: proc(n: Node, iterated: bool) -> string {
	items := list_get(n.a)
	if em_has_star(items) {
		s := em_temp(TY_SET, "rt_set_empty(0)")
		for item in items {
			if nodes[item].kind == .Starred {
				operand := nodes[item].a
				v := em_lower(operand)
				em_ln("rt_set_update(rt_val_set_ptr(", s, "), ", em_box(v, nodes[operand].type), ");")
			} else {
				v := em_lower(item)
				em_ln("rt_set_add(rt_val_set_ptr(", s, "), ", em_box(v, nodes[item].type), ");")
			}
		}
		return s
	}
	folded := false
	if !iterated && len(items) > 2 {
		folded = true
		for item in items {
			if !em_set_const_elem(item) {
				folded = false
				break
			}
		}
	}
	atoms := em_elements(items)
	arr := em_array(atoms)
	fn := "rt_set_display_const" if folded else "rt_set_display"
	return em_temp(TY_SET, fmt.tprintf("%s(%d, %s)", fn, len(items), arr))
}

// ---------------------------------------------------------------------------
// Dynamic operators (an operand of static type Value, List, Dict or Tuple)
// ---------------------------------------------------------------------------

em_dyn_binop :: proc(op: Op, l: string, lt: Type_Id, r: string, rt: Type_Id, res: Type_Id) -> string {
	lk := types[lt].kind
	rk := types[rt].kind
	// typed shortcuts for two containers of the same kind, or a container and a count
	if op == .Add && lk == .List && rk == .List {
		return em_temp(TY_LIST, fmt.tprintf("rt_list_concat(%s, %s)", l, r))
	}
	if op == .Add && lk == .Tuple && rk == .Tuple {
		return em_temp(TY_TUPLE, fmt.tprintf("rt_tuple_concat(%s, %s)", l, r))
	}
	if op == .Mul && lk == .List && em_is_intlike(rt) {
		return em_temp(TY_LIST, fmt.tprintf("rt_list_repeat(%s, %s)", l, em_count_from(r, rt)))
	}
	if op == .Mul && rk == .List && em_is_intlike(lt) {
		return em_temp(TY_LIST, fmt.tprintf("rt_list_repeat(%s, %s)", r, em_count_from(l, lt)))
	}
	if op == .Mul && lk == .Tuple && em_is_intlike(rt) {
		return em_temp(TY_TUPLE, fmt.tprintf("rt_tuple_repeat(%s, %s)", l, em_count_from(r, rt)))
	}
	if op == .Mul && rk == .Tuple && em_is_intlike(lt) {
		return em_temp(TY_TUPLE, fmt.tprintf("rt_tuple_repeat(%s, %s)", r, em_count_from(l, lt)))
	}
	fn: string
	inl := em_tmp < EM_INLINE_INT_TEMPS
	#partial switch op {
	case .Add:
		if em_appending(l) {
			fn = "rt_vappend" if inl else "rt_val_append"
		} else {
			fn = "rt_vadd" if inl else "rt_val_add"
		}
	case .Sub:
		fn = "rt_vsub" if inl else "rt_val_sub"
	case .Mul:
		fn = "rt_vmul" if inl else "rt_val_mul"
	case .Div:
		fn = "rt_val_truediv"
	case .Floor_Div:
		fn = "rt_vfloordiv" if inl else "rt_val_floordiv"
	case .Mod:
		fn = "rt_vmod" if inl else "rt_val_mod"
	case .Mat_Mul:
		fn = "rt_val_matmul"
	case .Pow:
		fn = "rt_val_pow_cx"
	case .Shl:
		fn = "rt_val_shl"
	case .Shr:
		fn = "rt_val_shr"
	case .Bit_And:
		fn = "rt_vand" if inl else "rt_val_and"
	case .Bit_Or:
		fn = "rt_vor" if inl else "rt_val_or"
	case .Bit_Xor:
		fn = "rt_vxor" if inl else "rt_val_xor"
	case:
		em_internal(0, "unexpected binary operator")
	}
	v := em_temp(TY_VALUE, fmt.tprintf("%s(%s, %s)", fn, em_box(l, lt), em_box(r, rt)))
	out := em_coerce_atom(v, TY_VALUE, res, 0)
	if fn == "rt_val_append" || fn == "rt_vappend" {
		em_append_last = out
	}
	return out
}

em_dyn_unary :: proc(fn: string, v: string, res: Type_Id, pos: u32) -> string {
	r := em_temp(TY_VALUE, fmt.tprintf("%s(%s)", fn, v))
	return em_coerce_atom(r, TY_VALUE, res, pos)
}

em_val_cmp_fn :: proc(op: Op) -> string {
	inl := em_tmp < EM_INLINE_INT_TEMPS
	#partial switch op {
	case .Eq:
		return "rt_veq" if inl else "rt_val_eq"
	case .Ne:
		return "rt_vne" if inl else "rt_val_ne"
	case .Lt:
		return "rt_vlt" if inl else "rt_val_lt"
	case .Le:
		return "rt_vle" if inl else "rt_val_le"
	case .Gt:
		return "rt_vgt" if inl else "rt_val_gt"
	case .Ge:
		return "rt_vge" if inl else "rt_val_ge"
	}
	em_internal(0, "unexpected comparison operator")
}

// `a in b` as a C boolean expression, by the static type of the container b.
em_contains :: proc(a: string, at: Type_Id, b: string, bt: Type_Id) -> string {
	#partial switch types[bt].kind {
	case .Str:
		if types[at].kind == .Str {
			return fmt.tprintf("rt_str_in(%s, %s)", a, b)
		}
		return fmt.tprintf("rt_val_contains(rt_val_str(%s), %s)", b, em_box(a, at))
	case .List:
		return fmt.tprintf("rt_list_contains(%s, %s)", b, em_box(a, at))
	case .Tuple:
		return fmt.tprintf("rt_tuple_contains(%s, %s)", b, em_box(a, at))
	case .Dict:
		return fmt.tprintf("rt_dict_has(%s, %s)", b, em_box(a, at))
	case .Value, .Num:
		return fmt.tprintf("rt_val_contains(%s, %s)", b, em_box(a, at))
	}
	em_internal(0, "`in` with a right operand that is not a container")
}

// A C boolean expression for the truth of node i (possibly an inline comparison).
em_cond :: proc(i: u32) -> string {
	n := nodes[i]
	if .Rt_Error in n.flags {
		return em_truth(emf_rt_expr(i), TY_VALUE)
	}
	#partial switch n.kind {
	case .Bool_Op:
		return em_cond_logic(i)
	case .Compare:
		return em_compare(i, true)
	case .Unary:
		if n.op == .Not {
			// `not not not ... x`: fold the chain instead of nesting one !( ) per `not` (C compilers give up around a thousand levels)
			count := 1
			inner := n.a
			for nodes[inner].kind == .Unary && nodes[inner].op == .Not && (.Rt_Error not_in nodes[inner].flags) {
				count += 1
				inner = nodes[inner].a
			}
			base := em_cond(inner)
			if count % 2 == 0 {
				return base
			}
			return fmt.tprintf("(%s)", em_negate(base))
		}
	}
	v := em_lower(i)
	return em_truth(v, n.type, ir_range_of(i))
}

em_unary :: proc(n: Node) -> string {
	#partial switch n.op {
	case .Not:
		return em_temp(TY_BOOL, em_negate(em_cond(n.a)))
	case .Neg:
		v := em_lower(n.a)
		t := nodes[n.a].type
		#partial switch types[t].kind {
		case .Value:
			return em_dyn_unary("rt_val_neg", v, n.type, n.pos)
		case .Float:
			return em_temp(TY_FLOAT, fmt.tprintf("-%s", v))
		case .Num:
			return em_num_result(em_temp(TY_NUM, fmt.tprintf("rt_num_neg(%s)", v)), n.type)
		}
		ar := ir_range_of(n.a)
		if ir_is_i64(ar) && ar.lo > min(i64) {
			return em_temp(TY_INT, fmt.tprintf("rt_pi(-%s)", em_i64_val(v, t)))
		}
		return em_temp(TY_INT, fmt.tprintf("rt_ineg(%s)", em_as_int(v, t)))
	case .Pos:
		v := em_lower(n.a)
		t := nodes[n.a].type
		#partial switch types[t].kind {
		case .Value:
			return em_dyn_unary("rt_val_pos", v, n.type, n.pos)
		case .Bool:
			return em_temp(TY_INT, em_as_int(v, t))
		case .Num:
			mask := types[t].a
			if mask & NUM_BOOL != 0 {
				// a bool tag becomes an int tag: x * 1 keeps every other value (-0.0, nan, inf) as it is
				return em_num_result(em_temp(TY_NUM, fmt.tprintf("rt_num_mul(%s, rt_num_int(1))", v)), n.type)
			}
			return em_num_result(v, n.type)
		}
		return v
	case .Invert:
		v := em_lower(n.a)
		t := nodes[n.a].type
		#partial switch types[t].kind {
		case .Value:
			return em_dyn_unary("rt_val_invert", v, n.type, n.pos)
		case .Num:
			return em_temp(TY_INT, fmt.tprintf("rt_val_to_pint(rt_num_xor(%s, rt_num_int(-1)))", v))
		}
		if ir_is_i64(ir_range_of(n.a)) {
			return em_temp(TY_INT, fmt.tprintf("rt_pi(~%s)", em_i64_val(v, t)))
		}
		return em_temp(TY_INT, fmt.tprintf("rt_iinvert(%s)", em_as_int(v, t)))
	}
	em_internal(n.pos, "unexpected unary operator")
}

em_binop :: proc(op: Op, l: string, lt: Type_Id, r: string, rt: Type_Id, res: Type_Id, lr := IR_TOP, rr := IR_TOP) -> string {
	if op == .Mod && lt == TY_STR {
		// printf-style formatting: the same runtime code as a Value % x whose left operand turns out to be a str
		return em_temp(TY_STR, fmt.tprintf("rt_str_format(%s, %s)", l, em_box(r, rt)))
	}
	if em_is_dyn(lt) || em_is_dyn(rt) || (op == .Pow && res == TY_VALUE) || (op == .Mul && ((lt == TY_STR && types[rt].kind == .Num) || (types[lt].kind == .Num && rt == TY_STR))) {
		return em_dyn_binop(op, l, lt, r, rt, res)
	}
	lk := types[lt].kind
	rk := types[rt].kind
	if types[res].kind == .Str {
		if op == .Add {
			if em_appending(l) {
				t := em_temp(TY_STR, fmt.tprintf("rt_str_append(%s, %s)", l, r))
				em_append_last = t
				return t
			}
			return em_temp(TY_STR, fmt.tprintf("rt_str_concat(%s, %s)", l, r))
		}
		if lk == .Str {
			return em_temp(TY_STR, fmt.tprintf("rt_str_repeat(%s, %s)", l, em_count_from(r, rt)))
		}
		return em_temp(TY_STR, fmt.tprintf("rt_str_repeat(%s, %s)", r, em_count_from(l, lt)))
	}
	if lk == .Num || rk == .Num || (op == .Pow && types[res].kind == .Num) {
		// a slot that may hold an int, a float or a bool: dispatch by tag at run time
		a := em_to_num(l, lt)
		b := em_to_num(r, rt)
		fn: string
		#partial switch op {
		case .Div:
			return em_temp(TY_FLOAT, fmt.tprintf("rt_num_truediv(%s, %s)", a, b))
		case .Add:
			fn = "rt_num_add"
		case .Sub:
			fn = "rt_num_sub"
		case .Mul:
			fn = "rt_num_mul"
		case .Floor_Div:
			fn = "rt_num_floordiv"
		case .Mod:
			fn = "rt_num_mod"
		case .Pow:
			fn = "rt_num_pow"
		case .Shl:
			fn = "rt_num_shl"
		case .Shr:
			fn = "rt_num_shr"
		case .Bit_And:
			fn = "rt_num_and"
		case .Bit_Or:
			fn = "rt_num_or"
		case .Bit_Xor:
			fn = "rt_num_xor"
		case:
			em_internal(0, "unsupported operator on a number whose type is decided at run time")
		}
		return em_num_result(em_temp(TY_NUM, fmt.tprintf("%s(%s, %s)", fn, a, b)), res)
	}
	is_float := types[res].kind == .Float
	#partial switch op {
	case .Add, .Sub, .Mul:
		if is_float {
			sym := "+" if op == .Add else ("-" if op == .Sub else "*")
			return em_temp(TY_FLOAT, fmt.tprintf("%s %s %s", em_as_float(l, lt), sym, em_as_float(r, rt)))
		}
		if ir_is_i64(ir_binop(op, lr, rr)) && ir_is_i64(lr) && ir_is_i64(rr) {
			sym := "+" if op == .Add else ("-" if op == .Sub else "*")
			return em_temp(TY_INT, fmt.tprintf("rt_pi(%s %s %s)", em_i64_val(l, lt), sym, em_i64_val(r, rt)))
		}
		fn := em_ifn("rt_iadd" if op == .Add else ("rt_isub" if op == .Sub else "rt_imul"))
		return em_temp(TY_INT, fmt.tprintf("%s(%s, %s)", fn, em_as_int(l, lt), em_as_int(r, rt)))
	case .Div:
		if lk != .Float && rk != .Float {
			return em_temp(TY_FLOAT, fmt.tprintf("rt_itruediv(%s, %s)", em_as_int(l, lt), em_as_int(r, rt)))
		}
		return em_temp(TY_FLOAT, fmt.tprintf("rt_truediv(%s, %s)", em_as_float(l, lt), em_as_float(r, rt)))
	case .Floor_Div, .Mod:
		if is_float {
			fn := "rt_floordiv_f" if op == .Floor_Div else "rt_mod_f"
			return em_temp(TY_FLOAT, fmt.tprintf("%s(%s, %s)", fn, em_as_float(l, lt), em_as_float(r, rt)))
		}
		if ir_is_i64(lr) && ir_is_i64(rr) && (rr.lo > 0 || (rr.hi < 0 && (rr.hi < -1 || lr.lo > min(i64)))) {
			if lr.lo >= 0 && rr.lo > 0 {
				sym := "/" if op == .Floor_Div else "%"
				return em_temp(TY_INT, fmt.tprintf("rt_pi(%s %s %s)", em_i64_val(l, lt), sym, em_i64_val(r, rt)))
			}
			fn := "rt_i64_fdiv" if op == .Floor_Div else "rt_i64_mod"
			return em_temp(TY_INT, fmt.tprintf("rt_pi(%s(%s, %s))", fn, em_i64_val(l, lt), em_i64_val(r, rt)))
		}
		fn := em_ifn("rt_ifloordiv" if op == .Floor_Div else "rt_imod")
		return em_temp(TY_INT, fmt.tprintf("%s(%s, %s)", fn, em_as_int(l, lt), em_as_int(r, rt)))
	case .Pow:
		if is_float {
			return em_temp(TY_FLOAT, fmt.tprintf("rt_pow_f(%s, %s)", em_as_float(l, lt), em_as_float(r, rt)))
		}
		return em_temp(TY_INT, fmt.tprintf("rt_ipow(%s, %s)", em_as_int(l, lt), em_as_int(r, rt)))
	case .Shl:
		if ir_is_i64(ir_shl(lr, rr)) {
			return em_temp(TY_INT, fmt.tprintf("rt_pi(rt_wrap((uint64_t)%s << %s))", em_i64_val(l, lt), em_i64_val(r, rt)))
		}
		return em_temp(TY_INT, fmt.tprintf("%s(%s, %s)", em_ifn("rt_ishl"), em_as_int(l, lt), em_as_int(r, rt)))
	case .Shr:
		if ir_is_i64(lr) && ir_is_i64(rr) && rr.lo >= 0 && rr.hi <= 62 {
			if lr.lo >= 0 {
				return em_temp(TY_INT, fmt.tprintf("rt_pi(%s >> %s)", em_i64_val(l, lt), em_i64_val(r, rt)))
			}
			return em_temp(TY_INT, fmt.tprintf("rt_pi(rt_i64_shr(%s, %s))", em_i64_val(l, lt), em_i64_val(r, rt)))
		}
		return em_temp(TY_INT, fmt.tprintf("%s(%s, %s)", em_ifn("rt_ishr"), em_as_int(l, lt), em_as_int(r, rt)))
	case .Bit_And, .Bit_Or, .Bit_Xor:
		sym := "&" if op == .Bit_And else ("|" if op == .Bit_Or else "^")
		if types[res].kind == .Bool {
			// two bools: plain conversion to rt_bool (`(x | 1) != 0` draws gcc's -Wtautological-compare)
			return em_temp(TY_BOOL, fmt.tprintf("(rt_bool)(%s %s %s)", em_as_i64(l, lt), sym, em_as_i64(r, rt)))
		}
		if ir_is_i64(lr) && ir_is_i64(rr) {
			if op == .Bit_Xor {
				return em_temp(TY_INT, fmt.tprintf("rt_pi((rt_int)%s ^ (rt_int)%s)", em_i64_val(l, lt), em_i64_val(r, rt)))
			}
			return em_temp(TY_INT, fmt.tprintf("rt_pi(%s %s %s)", em_i64_val(l, lt), sym, em_i64_val(r, rt)))
		}
		fn := em_ifn("rt_iand" if op == .Bit_And else ("rt_ior" if op == .Bit_Or else "rt_ixor"))
		return em_temp(TY_INT, fmt.tprintf("%s(%s, %s)", fn, em_as_int(l, lt), em_as_int(r, rt)))
	}
	em_internal(0, "unexpected binary operator")
}

em_bool_op :: proc(i: u32) -> string {
	n := nodes[i]
	if .Cond in n.flags {
		return em_cond_logic(i)
	}
	a := em_lower(n.a)
	res: string
	left := nodes[n.a]
	if left.kind == .Bool_Op && !(.Cond in left.flags) && !(.Rt_Error in left.flags) && left.type == n.type {
		// `a and b or c ...`: the left operand is the result temp of the shorter chain and nothing else reads it,
		// so extend it in place. One temp for the whole chain, not one per link: GCC 14 -O2 needs far more memory
		// for one temp per link, and so does clang for a module-level `not g or not g or ...`.
		res = a
	} else {
		res = em_temp(n.type, em_coerce(a, nodes[n.a].type, n.type, n.pos))
	}
	t := em_truth(res, n.type)
	em_ln("if (", t if n.op == .And else em_negate(t), ") {")
	em_ind += 1
	b := em_lower(n.b)
	em_ln(res, " = ", em_coerce(b, nodes[n.b].type, n.type, n.pos), ";")
	em_ind -= 1
	em_ln("}")
	return res
}

// `and`/`or` in condition context: a bool temp from truthiness only.
em_cond_logic :: proc(i: u32) -> string {
	n := nodes[i]
	a := em_cond(n.a)
	res := em_temp(TY_BOOL, a)
	em_ln("if (", res if n.op == .And else em_negate(res), ") {")
	em_ind += 1
	b := em_cond(n.b)
	em_ln(res, " = ", b, ";")
	em_ind -= 1
	em_ln("}")
	return res
}

em_if_exp :: proc(n: Node) -> string {
	// `a if c1 else b if c2 else d ...`: the else branch is again a conditional expression of the same type. Emit the
	// whole chain as one flat `do { if (c1) { r = a; break; } if (c2) { r = b; break; } r = d; } while (0)`, not one
	// nested `else { ... }` block per link (clang stops at 2048 nested brackets). Each condition runs only when
	// the earlier ones were false, as before.
	links := make([dynamic]Node, 0, 4, context.temp_allocator)
	append(&links, n)
	last := n.c
	for nodes[last].kind == .If_Exp && !(.Rt_Error in nodes[last].flags) && nodes[last].type == n.type {
		append(&links, nodes[last])
		last = nodes[last].c
	}
	if len(links) > 1 {
		res := em_temp(n.type, em_zero(n.type))
		em_ln("do {")
		em_ind += 1
		for ln in links {
			c := em_cond(ln.a)
			em_ln("if (", em_strip(c), ") {")
			em_ind += 1
			a := em_lower(ln.b)
			em_ln(res, " = ", em_coerce(a, nodes[ln.b].type, n.type, n.pos), ";")
			em_ln("break;")
			em_ind -= 1
			em_ln("}")
		}
		b := em_lower(last)
		em_ln(res, " = ", em_coerce(b, nodes[last].type, n.type, n.pos), ";")
		em_ind -= 1
		em_ln("} while (0);")
		if types[n.type].kind == .None {
			em_ln("(void)", res, ";") // a None result is never read
		}
		return res
	}
	c := em_cond(n.a)
	res := em_temp(n.type, em_zero(n.type))
	em_ln("if (", em_strip(c), ") {")
	em_ind += 1
	a := em_lower(n.b)
	em_ln(res, " = ", em_coerce(a, nodes[n.b].type, n.type, n.pos), ";")
	em_ind -= 1
	em_ln("} else {")
	em_ind += 1
	b := em_lower(n.c)
	em_ln(res, " = ", em_coerce(b, nodes[n.c].type, n.type, n.pos), ";")
	em_ind -= 1
	em_ln("}")
	if types[n.type].kind == .None {
		em_ln("(void)", res, ";") // a None result is never read
	}
	return res
}

// After this many temps in one function the int operations are emitted as plain calls (rt_iadd_o ...) instead of inline fast paths:
// the program 'x + x + ... + x' with 8000 terms made the C compiler's time grow with the square of the inlined code.
EM_INLINE_INT_TEMPS :: 400

em_ifn :: proc(name: string) -> string {
	if em_tmp > EM_INLINE_INT_TEMPS {
		return fmt.tprintf("%s_o", name)
	}
	return name
}

// The rt_pint comparison function of an operator.
em_icmp_fn :: proc(op: Op) -> string {
	#partial switch op {
	case .Eq:
		return em_ifn("rt_ieq")
	case .Ne:
		return em_ifn("rt_ine")
	case .Lt:
		return em_ifn("rt_ilt")
	case .Le:
		return em_ifn("rt_ile")
	case .Gt:
		return em_ifn("rt_igt")
	case .Ge:
		return em_ifn("rt_ige")
	}
	em_internal(0, "unexpected comparison operator")
}

// C expression for the result code c of rt_cmp_if/rt_cmp_fi (-1, 0, 1, or 2 for unordered).
em_cmp_code :: proc(op: Op, c: string) -> string {
	#partial switch op {
	case .Eq:
		return fmt.tprintf("(%s == 0)", c)
	case .Ne:
		return fmt.tprintf("(%s != 0)", c)
	case .Lt:
		return fmt.tprintf("(%s < 0)", c)
	case .Le:
		return fmt.tprintf("(%s <= 0)", c)
	case .Gt:
		return fmt.tprintf("(%s == 1)", c)
	case .Ge:
		return fmt.tprintf("(%s == 0 || %s == 1)", c, c)
	}
	em_internal(0, "unexpected comparison operator")
}

em_op_text :: proc(op: Op) -> string {
	#partial switch op {
	case .Eq:
		return "=="
	case .Ne:
		return "!="
	case .Lt:
		return "<"
	case .Le:
		return "<="
	case .Gt:
		return ">"
	case .Ge:
		return ">="
	}
	em_internal(0, "unexpected comparison operator")
}

em_compare_expr :: proc(op: Op, a: string, at: Type_Id, b: string, bt: Type_Id, ar := IR_TOP, br := IR_TOP) -> string {
	ak := types[at].kind
	bk := types[bt].kind
	#partial switch op {
	case .In:
		return em_contains(a, at, b, bt)
	case .Not_In:
		return em_negate(em_contains(a, at, b, bt))
	case .Is, .Is_Not:
		// decided by the static types (`x is None`, `None is x`); the operands were evaluated once.
		if ak != .None && bk != .None {
			verdict := 0 // 1: always true, 2: always false, 0: tested at run time
			if a == b && !em_is_temp(a) {
				verdict = 1 // the same variable read twice
			} else if ck_identity_never(at, bt) {
				verdict = 2
			}
			if verdict == 0 {
				ident := fmt.tprintf("rt_val_is(%s, %s)", em_box(a, at), em_box(b, bt))
				return ident if op == .Is else em_negate(ident)
			}
			for v in ([2]string{a, b}) {
				if em_is_temp(v) {
					em_ln("(void)", v, ";")
				}
			}
			return "true" if (verdict == 1) == (op == .Is) else "false"
		}
		// A Value is tested at run time.
		test := "false"
		runtime := false
		if ak == .None && bk == .None {
			test = "true"
		} else if ak == .None && bk == .Value {
			test = fmt.tprintf("rt_val_is_none(%s)", b)
			runtime = true
		} else if bk == .None && ak == .Value {
			test = fmt.tprintf("rt_val_is_none(%s)", a)
			runtime = true
		}
		if runtime {
			return test if op == .Is else em_negate(test)
		}
		for v in ([2]string{a, b}) {
			if em_is_temp(v) {
				em_ln("(void)", v, ";")
			}
		}
		return "true" if (test == "true") == (op == .Is) else "false"
	}
	if em_is_dyn(at) || em_is_dyn(bt) {
		return fmt.tprintf("%s(%s, %s)", em_val_cmp_fn(op), em_box(a, at), em_box(b, bt))
	}
	if (op == .Eq || op == .Ne) && (ak == .None || bk == .None) {
		// `x == None` / `x != None`: equal only when both sides are None; the operands were evaluated once
		for v in ([2]string{a, b}) {
			if em_is_temp(v) {
				em_ln("(void)", v, ";")
			}
		}
		same := ak == .None && bk == .None
		return "true" if same == (op == .Eq) else "false"
	}
	if (op == .Eq || op == .Ne) && (ak == .Str) != (bk == .Str) {
		// a str against a number (or a container): never equal; the operands were evaluated once
		emf_discard(a)
		emf_discard(b)
		return "false" if op == .Eq else "true"
	}
	if ak == .Str && bk == .Str {
		#partial switch op {
		case .Eq:
			return fmt.tprintf("rt_str_eq(%s, %s)", a, b)
		case .Ne:
			return fmt.tprintf("!rt_str_eq(%s, %s)", a, b)
		}
		return fmt.tprintf("(rt_str_cmp(%s, %s) %s 0)", a, b, em_op_text(op))
	}
	if ak == .Num || bk == .Num {
		c := em_temp_c("int", fmt.tprintf("rt_num_cmp(%s, %s)", em_to_num(a, at), em_to_num(b, bt)))
		return em_cmp_code(op, c)
	}
	if ak == .Float && bk != .Float {
		c := em_temp_c("int", fmt.tprintf("rt_cmp_fp(%s, %s)", a, em_as_int(b, bt)))
		return em_cmp_code(op, c)
	}
	if bk == .Float && ak != .Float {
		c := em_temp_c("int", fmt.tprintf("rt_cmp_pf(%s, %s)", em_as_int(a, at), b))
		return em_cmp_code(op, c)
	}
	if ak == .Int || bk == .Int {
		if ir_is_i64(ar) && ir_is_i64(br) {
			ax := em_i64_val(a, at)
			bx := em_i64_val(b, bt)
			if ax == bx {
				bx = em_temp_c("rt_int", bx)
			}
			return fmt.tprintf("(%s %s %s)", ax, em_op_text(op), bx)
		}
		// an int against an int or a bool: exact, beyond 64 bits too (a bool is converted to a plain int)
		return fmt.tprintf("%s(%s, %s)", em_icmp_fn(op), em_as_int(a, at), em_as_int(b, bt))
	}
	x := a
	y := b
	// ordering two bools goes through ints, because clang warns about `t <= true` (always true) with -Wtautological-constant-compare
	if ak != bk || (ak == .Bool && op != .Eq && op != .Ne) {
		x = em_as_i64(a, at)
		y = em_as_i64(b, bt)
		y = em_temp_c("rt_int", y)
	} else if x == y {
		// `x == x` on a plain name would trip -Wtautological-compare
		y = em_temp(at, y)
	}
	return fmt.tprintf("(%s %s %s)", x, em_op_text(op), y)
}

em_richcmp_code :: proc(op: Op) -> int {
	#partial switch op {
	case .Eq: return 0
	case .Ne: return 1
	case .Lt: return 2
	case .Le: return 3
	case .Gt: return 4
	case .Ge: return 5
	}
	return -1
}

// A comparison chain `a < b < c`: every operand is evaluated once, later operands only if needed.
em_compare :: proc(i: u32, inline_ok: bool) -> string {
	n := nodes[i]
	pairs := list_get(n.b)
	count := len(pairs) / 2
	x := em_lower(n.a)
	xt := nodes[n.a].type
	xr := ir_range_of(n.a)
	y := em_lower(pairs[1])
	yt := nodes[pairs[1]].type
	yr := ir_range_of(pairs[1])
	if n.type == TY_VALUE {
		op0 := Op(pairs[0])
		code0 := em_richcmp_code(op0)
		e0: string
		if code0 >= 0 && (em_is_dyn(xt) || em_is_dyn(yt)) {
			e0 = fmt.tprintf("rt_val_richcmp(%d, %s, %s)", code0, em_box(x, xt), em_box(y, yt))
		} else {
			e0 = fmt.tprintf("rt_val_bool(%s)", em_compare_expr(op0, x, xt, y, yt, xr, yr))
		}
		if count == 1 {
			r0 := em_temp(TY_VALUE, e0)
			if inline_ok {
				return fmt.tprintf("rt_val_truthy(%s)", r0)
			}
			return r0
		}
		res := em_temp(TY_VALUE, e0)
		em_ln("do {")
		em_ind += 1
		for k in 1 ..< count {
			em_ln("if (!rt_val_truthy(", res, ")) break;")
			x, xt, xr = y, yt, yr
			y = em_lower(pairs[2 * k + 1])
			yt = nodes[pairs[2 * k + 1]].type
			yr = ir_range_of(pairs[2 * k + 1])
			opk := Op(pairs[2 * k])
			codek := em_richcmp_code(opk)
			next: string
			if codek >= 0 && (em_is_dyn(xt) || em_is_dyn(yt)) {
				next = fmt.tprintf("rt_val_richcmp(%d, %s, %s)", codek, em_box(x, xt), em_box(y, yt))
			} else {
				next = fmt.tprintf("rt_val_bool(%s)", em_compare_expr(opk, x, xt, y, yt, xr, yr))
			}
			em_ln(res, " = ", next, ";")
		}
		em_ind -= 1
		em_ln("} while (0);")
		if inline_ok {
			return fmt.tprintf("rt_val_truthy(%s)", res)
		}
		return res
	}
	e := em_compare_expr(Op(pairs[0]), x, xt, y, yt, xr, yr)
	if count == 1 {
		if inline_ok {
			return e
		}
		return em_temp(TY_BOOL, e)
	}
	res := em_temp(TY_BOOL, e)
	// Every later link runs only while the earlier ones held. One flat `do { ... } while (0)` with a `break` per
	// link, not one nested `if` per link: clang stops at 2048 nested brackets.
	em_ln("do {")
	em_ind += 1
	for k in 1 ..< count {
		em_ln("if (!", res, ") break;")
		x, xt, xr = y, yt, yr
		y = em_lower(pairs[2 * k + 1])
		yt = nodes[pairs[2 * k + 1]].type
		yr = ir_range_of(pairs[2 * k + 1])
		next := em_compare_expr(Op(pairs[2 * k]), x, xt, y, yt, xr, yr)
		em_ln(res, " = ", next, ";")
	}
	em_ind -= 1
	em_ln("} while (0);")
	return res
}

// ---------------------------------------------------------------------------
// Calls
// ---------------------------------------------------------------------------

em_call :: proc(n: Node) -> string {
	if n.builtin == .None && Method(n.d) == .Call_Value {
		return emf_value_call(n)
	}
	if n.builtin == .None && Method(n.d) == .Construct {
		return emc_construct(n)
	}
	if n.builtin == .None && Method(n.d) == .Construct_Dyn {
		return emc_construct_dyn(n)
	}
	if n.builtin == .None && Method(n.d) == .Super_Call {
		return emc_super_call(n)
	}
	if n.builtin == .None && Method(n.d) == .User_Direct {
		return emc_method_direct(n)
	}
	if n.builtin == .None && n.d != 0 {
		return em_method_call(n)
	}
	args := list_get(n.b)
	#partial switch n.builtin {
	case .None:
		return em_user_call(n)
	case .Math_Fn:
		return emm_module_call(n)
	case .Sorted:
		return emi_sorted(n)
	case .Enumerate, .Zip, .Reversed:
		em_internal(n.pos, "enumerate / zip / reversed outside an iteration")
	case .Print:
		return em_print(n)
	case .Len:
		a := em_lower(args[0])
		#partial switch types[nodes[args[0]].type].kind {
		case .Str:
			return em_temp(TY_INT, fmt.tprintf("rt_pi(rt_str_len(%s))", a))
		case .List:
			return em_temp(TY_INT, fmt.tprintf("rt_pi(rt_list_len(%s))", a))
		case .Dict:
			return em_temp(TY_INT, fmt.tprintf("rt_pi(rt_dict_len(%s))", a))
		case .Tuple:
			return em_temp(TY_INT, fmt.tprintf("rt_pi(rt_tuple_len(%s))", a))
		case .Value, .Num:
			return em_temp(TY_INT, fmt.tprintf("rt_pi(rt_val_len(%s))", a))
		}
		em_internal(n.pos, "len() of an unsupported type")
	case .Abs:
		a := em_lower(args[0])
		t := nodes[args[0]].type
		#partial switch types[t].kind {
		case .Int:
			ar := ir_range_of(args[0])
			if ir_is_i64(ar) && ar.lo > min(i64) {
				return em_temp(TY_INT, fmt.tprintf("rt_pi(rt_i64_abs(%s))", em_i64_val(a, t)))
			}
			return em_temp(TY_INT, fmt.tprintf("rt_iabs(%s)", a))
		case .Float:
			return em_temp(TY_FLOAT, fmt.tprintf("fabs(%s)", a))
		case .Bool:
			return em_temp(TY_INT, em_as_int(a, t))
		case .Num:
			return em_num_result(em_temp(TY_NUM, fmt.tprintf("rt_num_abs(%s)", a)), n.type)
		case .Value:
			if n.type == TY_FLOAT {
				return em_temp(TY_FLOAT, fmt.tprintf("rt_complex_abs(%s)", a))
			}
			return em_temp(TY_VALUE, fmt.tprintf("rt_val_abs(%s)", a))
		}
		em_internal(n.pos, "abs() of an unsupported type")
	case .Min:
		if len(args) == 1 && nodes[args[0]].kind == .Gen_Exp {
			return emg_minmax(n, nodes[args[0]])
		}
		if n.c != 0 {
			return emi_minmax_key(n)
		}
		if len(args) == 1 {
			return em_minmax_iter(n, "rt_val_min")
		}
		return em_minmax(n, false)
	case .Max:
		if len(args) == 1 && nodes[args[0]].kind == .Gen_Exp {
			return emg_minmax(n, nodes[args[0]])
		}
		if n.c != 0 {
			return emi_minmax_key(n)
		}
		if len(args) == 1 {
			return em_minmax_iter(n, "rt_val_max")
		}
		return em_minmax(n, true)
	case .Int:
		if len(args) == 2 || n.c != 0 {
			a0 := em_box(em_lower(args[0]), nodes[args[0]].type)
			base_node := args[1] if len(args) == 2 else list_get(n.c)[1]
			a1 := em_box(em_lower(base_node), nodes[base_node].type)
			return em_temp(TY_INT, fmt.tprintf("rt_val_as_pint(rt_val_call(rt_val_class(&rt_type_int), %s, 2))", em_array([]string{a0, a1})))
		}
		a := em_lower(args[0])
		t := nodes[args[0]].type
		#partial switch types[t].kind {
		case .Int:
			return a
		case .Bool:
			return em_temp(TY_INT, em_as_int(a, t))
		case .Float:
			return em_temp(TY_INT, fmt.tprintf("rt_ifrom_float(%s)", a))
		case .Num:
			return em_temp(TY_INT, fmt.tprintf("rt_val_to_pint(rt_val_to_int(%s))", a))
		case .Str:
			return em_temp(TY_INT, fmt.tprintf("rt_str_to_pint(%s)", a))
		case .Value:
			return em_temp(TY_INT, fmt.tprintf("rt_val_as_pint(rt_val_call(rt_val_class(&rt_type_int), %s, 1))", em_array([]string{a})))
		}
		em_internal(n.pos, "int() of an unsupported type")
	case .Float:
		a := em_lower(args[0])
		t := nodes[args[0]].type
		#partial switch types[t].kind {
		case .Float:
			return a
		case .Int, .Bool:
			return em_temp(TY_FLOAT, em_as_float(a, t))
		case .Num:
			return em_temp(TY_FLOAT, fmt.tprintf("rt_num_to_float(%s)", a))
		case .Str:
			return em_temp(TY_FLOAT, fmt.tprintf("rt_str_to_float(%s)", a))
		case .Value:
			return em_temp(TY_FLOAT, fmt.tprintf("rt_val_as_float(rt_val_call(rt_val_class(&rt_type_float), %s, 1))", em_array([]string{a})))
		}
		em_internal(n.pos, "float() of an unsupported type")
	case .Str:
		if n.e == 1 {
			arr, cnt := em_codec_array(n)
			r := em_temp(TY_VALUE, fmt.tprintf("rt_val_call(rt_val_class(&rt_type_str), %s, %d)", arr, cnt))
			return em_temp(TY_STR, fmt.tprintf("rt_val_as_str(%s)", r))
		}
		a := em_lower(args[0])
		return em_to_str(a, nodes[args[0]].type)
	case .Bool:
		a := em_lower(args[0])
		t := nodes[args[0]].type
		if types[t].kind == .Bool {
			return a
		}
		return em_temp(TY_BOOL, em_truth(a, t))
	case .Repr:
		a := em_lower(args[0])
		t := nodes[args[0]].type
		#partial switch types[t].kind {
		case .Str:
			return em_temp(TY_STR, fmt.tprintf("rt_str_repr(%s)", a))
		case .Int, .Float, .Bool, .None, .Num:
			return em_to_str(a, t) // repr and str agree for these
		}
		return em_temp(TY_STR, fmt.tprintf("rt_val_repr(%s)", em_box(a, t)))
	case .Bytes_Lit:
		return em_bytes_lit(n)
	case .Bytes, .Bytearray:
		arr, cnt := em_codec_array(n)
		r := em_temp(TY_VALUE, fmt.tprintf("rt_bytes_new_call(%s, %s, %d)", "RT_T_BYTES" if n.builtin == .Bytes else "RT_T_BYTEARRAY", arr, cnt))
		return em_coerce_atom(r, TY_VALUE, n.type, n.pos)
	case .Memoryview:
		a := em_lower(args[0])
		arr := em_array([]string{em_box(a, nodes[args[0]].type)})
		r := em_temp(TY_VALUE, fmt.tprintf("rt_memoryview_new(%s, 1)", arr))
		return em_coerce_atom(r, TY_VALUE, n.type, n.pos)
	case .Isinstance:
		return em_isinstance(n)
	case .Misc_Fn:
		return em_misc_call(n)
	case .List:
		if len(args) == 0 {
			return em_temp(TY_LIST, "rt_list_new()")
		}
		if nodes[args[0]].kind == .Gen_Exp || (nodes[args[0]].kind == .List_Comp && nodes[args[0]].c == 0) {
			return em_lower(args[0]) // already a fresh list
		}
		it := em_iterable_arg(args[0])
		return em_temp(TY_LIST, fmt.tprintf("rt_val_as_list(rt_val_to_list(%s))", it))
	case .Tuple:
		if len(args) == 0 {
			return em_temp(TY_TUPLE, "rt_tuple_empty()")
		}
		it := em_iterable_arg(args[0])
		return em_temp(TY_TUPLE, fmt.tprintf("rt_val_as_tuple(rt_val_to_tuple(%s))", it))
	case .Sum:
		kws := list_get(n.c)
		start_node: u32 = args[1] if len(args) == 2 else 0
		for k := 0; k + 1 < len(kws); k += 2 {
			if intern_get(kws[k]) == "start" {
				start_node = kws[k + 1]
			}
		}
		if start_node == 0 && len(args) == 1 && nodes[args[0]].kind == .Gen_Exp {
			return emg_sum(n, nodes[args[0]])
		}
		it := em_iterable_arg(args[0])
		r: string
		if start_node != 0 {
			sv := em_box(em_lower(start_node), nodes[start_node].type)
			r = em_temp(TY_VALUE, fmt.tprintf("rt_val_sum_start(%s, %s)", it, sv))
		} else {
			r = em_temp(TY_VALUE, fmt.tprintf("rt_val_sum(%s)", it))
		}
		return em_coerce_atom(r, TY_VALUE, n.type, n.pos)
	case .Ord:
		a := em_lower(args[0])
		t := nodes[args[0]].type
		if types[t].kind == .Str {
			return em_temp(TY_INT, fmt.tprintf("rt_pi(rt_ord(%s))", a))
		}
		return em_temp(TY_INT, fmt.tprintf("rt_pi(rt_ord_val(%s))", em_coerce_atom(a, t, TY_VALUE, n.pos)))
	case .Chr:
		a := em_lower(args[0])
		at := nodes[args[0]].type
		arg := em_int_from(a, at) if types[at].kind == .Value else em_count_from(a, at)
		return em_temp(TY_STR, fmt.tprintf("rt_chr(%s)", arg))
	case .Hasattr, .Getattr, .Setattr, .Delattr:
		return emc_attr_builtin(n)
	case .Globals:
		return em_temp(TY_DICT, "rt_globals_dict()")
	case .Exc_Class:
		cls := em_exc_cname(intern_get(nodes[n.a].a))
		res: string
		if len(args) == 0 {
			res = em_temp(TY_VALUE, fmt.tprintf("rt_exc_make(&rt_exc_%s, 0, NULL)", cls))
		} else {
			arr := em_array(em_elements(args))
			res = em_temp(TY_VALUE, fmt.tprintf("rt_exc_make(&rt_exc_%s, %d, %s)", cls, len(args), arr))
		}
		if n.c != 0 {
			kws := list_get(n.c)
			for k := 0; k + 1 < len(kws); k += 2 {
				kn := intern_get(kws[k])
				kv := em_box(em_lower(kws[k + 1]), nodes[kws[k + 1]].type)
				em_ln(fmt.tprintf("rt_val_setattr(%s, rt_name_c(%s), %s);", res, emf_c_lit(kn), kv))
			}
		}
		return res
	case .Cur_Exc:
		return em_temp(TY_VALUE, "rt_handled")
	case .Unpack:
		a := em_iterable_arg(args[0])
		cnt := em_int_from(em_lower(args[1]), nodes[args[1]].type)
		star := em_int_from(em_lower(args[2]), nodes[args[2]].type)
		return em_temp(TY_LIST, fmt.tprintf("rt_unpack(%s, %s, %s)", a, cnt, star))
	case .Set, .Frozenset:
		frozen := 1 if n.builtin == .Frozenset else 0
		if len(args) == 0 {
			return em_temp(TY_SET, fmt.tprintf("rt_set_empty(%d)", frozen))
		}
		if nodes[args[0]].kind == .Gen_Exp {
			return emg_set(n, nodes[args[0]])
		}
		it := em_iterable_arg(args[0])
		return em_temp(TY_SET, fmt.tprintf("rt_set_from(%s, %d)", it, frozen))
	case .Range:
		start, stop, step := em_range_args(n)
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_rangep(%s, %s, %s)", start, stop, step))
	case .Object_Cls:
		return emc_call_kw(n, "rt_val_class(&rt_type_object)")
	case .Map:
		return emc_call_kw(n, "rt_val_class(&rt_type_map)")
	case .Filter:
		return emc_call_kw(n, "rt_val_class(&rt_type_filter)")
	case .Open:
		em_use_native_mod("_io")
		return emc_call_kw(n, "rt_io_open_val()")
	case .Frozendict:
		return emc_call_kw(n, "rt_val_class(&rt_type_frozendict)")
	case .Complex_Cls:
		return emc_call_kw(n, "rt_val_class(&rt_type_complex)")
	case .Slice_Cls:
		return emc_call_kw(n, "rt_val_class(&rt_type_slice)")
	case .Sentinel_Cls:
		return emc_call_kw(n, "rt_val_class(&rt_type_sentinel)")
	case .Vars:
		v := em_lower(args[0])
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_getattr(%s, rt_name_c(\"__dict__\"))", em_box(v, nodes[args[0]].type)))
	case .Eval:
		em_use_native_mod("_eval")
		return emc_call_kw(n, "rt_eval_fn_val()")
	case .Exec:
		em_use_native_mod("_eval")
		return emc_call_kw(n, "rt_exec_fn_val()")
	case .Compile:
		em_use_native_mod("_eval")
		return emc_call_kw(n, "rt_compile_fn_val()")
	case .Dunder_Import:
		em_use_native_mod("_eval")
		return emc_call_kw(n, "rt_builtin_import_val()")
	case .Dict:
		return emc_call_kw(n, "rt_val_class(&rt_type_dict)")
	case .Any, .All:
		return emg_any_all(n)
	case .Closure:
		f := em_lower(args[0])
		env := em_lower(args[1])
		dflt := em_lower(args[2])
		return em_temp(TY_VALUE, fmt.tprintf("rt_closure_new(%s, %s, %s, %s)", em_box(f, nodes[args[0]].type), em_box(env, nodes[args[1]].type),
			em_box(dflt, nodes[args[2]].type), emf_c_lit(intern_get(nodes[args[3]].a))))
	case .Cell:
		return em_temp(TY_LIST, "rt_val_list_ptr(rt_cell_new())")
	case .Property:
		vals: [4]string
		for i in 0 ..< 4 {
			vals[i] = "rt_val_none()"
		}
		for i in 0 ..< len(args) {
			v := em_lower(args[i])
			vals[i] = em_box(v, nodes[args[i]].type)
		}
		kw := list_get(n.c)
		for k := 0; k + 1 < len(kw); k += 2 {
			kn := intern_get(kw[k])
			slot := 0
			switch kn {
			case "fget": slot = 0
			case "fset": slot = 1
			case "fdel": slot = 2
			case "doc": slot = 3
			}
			v := em_lower(kw[k + 1])
			vals[slot] = em_box(v, nodes[kw[k + 1]].type)
		}
		return em_temp(TY_VALUE, fmt.tprintf("rt_property_new(%s, %s, %s, %s)", vals[0], vals[1], vals[2], vals[3]))
	case .Classmethod, .Staticmethod:
		f := em_lower(args[0])
		return em_temp(TY_VALUE, fmt.tprintf("%s(%s)", "rt_classmethod_new" if n.builtin == .Classmethod else "rt_staticmethod_new", em_box(f, nodes[args[0]].type)))
	case .Yield:
		return emg_yield(n)
	case .With_Fn:
		wargs := list_get(n.b)
		w0 := em_box(em_lower(wargs[0]), nodes[wargs[0]].type)
		wname := intern_get(nodes[n.a].a)
		wfn := fmt.tprintf("rt_%s", wname[len("__canopy_"):])
		if len(wargs) == 4 {
			w1 := em_box(em_lower(wargs[1]), nodes[wargs[1]].type)
			w2 := em_box(em_lower(wargs[2]), nodes[wargs[2]].type)
			w3 := em_box(em_lower(wargs[3]), nodes[wargs[3]].type)
			return em_temp(TY_VALUE, fmt.tprintf("%s(%s, %s, %s, %s)", wfn, w0, w1, w2, w3))
		}
		if len(wargs) == 2 {
			w1 := em_box(em_lower(wargs[1]), nodes[wargs[1]].type)
			return em_temp(TY_BOOL if wname == "__canopy_with_exit" else TY_VALUE, fmt.tprintf("%s(%s, %s)", wfn, w0, w1))
		}
		return em_temp(TY_VALUE, fmt.tprintf("%s(%s)", wfn, w0))
	case .Pybridge_Fn:
		pargs := list_get(n.b)
		pname := intern_get(nodes[n.a].a)
		if pname == "__canopy_pybridge_import" {
			a0 := em_lower(pargs[0])
			return em_temp(TY_VALUE, fmt.tprintf("rt_pybridge_import(%s)", a0))
		}
		a0 := em_box(em_lower(pargs[0]), nodes[pargs[0]].type)
		a1 := em_lower(pargs[1])
		a2 := em_lower(pargs[2])
		return em_temp(TY_VALUE, fmt.tprintf("rt_pybridge_from(%s, %s, %s)", a0, a1, a2))
	case .Next, .Iter:
		nargs := list_get(n.b)
		a0: string
		if n.builtin == .Iter && len(nargs) == 1 && nodes[nargs[0]].kind == .Call && nodes[nargs[0]].builtin == .Range {
			start, stop, step := em_range_args(nodes[nargs[0]])
			a0 = em_temp(TY_VALUE, fmt.tprintf("rt_val_range_lazy(%s, %s, %s)", start, stop, step))
		} else {
			a0 = em_box(em_lower(nargs[0]), nodes[nargs[0]].type)
		}
		a1 := "rt_val_none()"
		if len(nargs) > 1 {
			a1 = em_box(em_lower(nargs[1]), nodes[nargs[1]].type)
		}
		fname := "rt_next_builtin" if n.builtin == .Next else "rt_iter_builtin"
		return em_temp(TY_VALUE, fmt.tprintf("%s(%s, %d, %s)", fname, a0, 1 if len(nargs) > 1 else 0, a1))
	case .Yield_From:
		return emg_yield_from(n)
	case .Await:
		return emg_yield_from(n)
	case .Cell_Get:
		c := em_lower(args[0])
		label := intern_get(nodes[args[1]].a)
		if .Cls_Ns_Lookup in n.flags && em_cbody_ns_sym != 0 {
			ns_cname := em_box(fmt.tprintf("py_%s", intern_get(symbols[em_cbody_ns_sym].name)), symbols[em_cbody_ns_sym].type)
			t := em_temp(TY_VALUE, "rt_val_none()")
			em_ln("{")
			em_ind += 1
			em_ln("rt_val _nsv = rt_val_none();")
			em_ln(fmt.tprintf("if (!rt_cls_ns_try(%s, %s, &_nsv)) {{", ns_cname, emf_c_lit(label[1:])))
			em_ind += 1
			em_ln(fmt.tprintf("_nsv = rt_cell_get(%s, %s, %d);", em_box(c, nodes[args[0]].type), emf_c_lit(label[1:]), 1 if label[0] == 'f' else 0))
			em_ind -= 1
			em_ln("}")
			em_ln(fmt.tprintf("%s = _nsv;", t))
			em_ind -= 1
			em_ln("}")
			return t
		}
		return em_temp(TY_VALUE, fmt.tprintf("rt_cell_get(%s, %s, %d)", em_box(c, nodes[args[0]].type), emf_c_lit(label[1:]), 1 if label[0] == 'f' else 0))
	case .Cls_Prepare:
		if n.c != 0 {
			return emc_call_kw(n, "rt_cls_prepare_fn()")
		}
		p0 := em_lower(args[0])
		p1 := em_lower(args[1])
		p2 := em_lower(args[2])
		return em_temp(TY_VALUE, fmt.tprintf("rt_cls_prepare(%s, %s, %s, NULL, NULL, 0)", em_box(p0, nodes[args[0]].type), em_box(p1, nodes[args[1]].type), em_box(p2, nodes[args[2]].type)))
	case .Cls_Ns_Req:
		ns := em_lower(args[0])
		key := intern_get(nodes[args[1]].a)
		return em_temp(TY_VALUE, fmt.tprintf("rt_cls_ns_req(%s, %s)", em_box(ns, nodes[args[0]].type), emf_c_lit(key)))
	case .Cls_Ns_Set:
		ns := em_lower(args[0])
		key := intern_get(nodes[args[1]].a)
		val := em_lower(args[2])
		return em_temp(TY_VALUE, fmt.tprintf("rt_cls_ns_set(%s, %s, %s)", em_box(ns, nodes[args[0]].type), emf_c_lit(key), em_box(val, nodes[args[2]].type)))
	case .Mod_New:
		name := intern_get(nodes[args[0]].a)
		if len(args) == 4 {
			origin := intern_get(nodes[args[1]].a)
			pkg_dir := intern_get(nodes[args[2]].a)
			pkg_name := intern_get(nodes[args[3]].a)
			return em_temp(TY_VALUE, fmt.tprintf("rt_mod_register_meta(RT_STR(%s), RT_STR(%s), RT_STR(%s), RT_STR(%s))",
				emf_c_lit(name), emf_c_lit(origin), emf_c_lit(pkg_dir), emf_c_lit(pkg_name)))
		}
		return em_temp(TY_VALUE, fmt.tprintf("rt_mod_register(RT_STR(%s))", emf_c_lit(name)))
	case .Cls_Set_Names:
		cls_v := em_lower(args[0])
		return em_temp(TY_NONE, fmt.tprintf("(rt_class_set_names(%s), 0)", em_box(cls_v, nodes[args[0]].type)))
	case .Mod_Set:
		mv := em_box(em_lower(args[0]), nodes[args[0]].type)
		key := intern_get(nodes[args[1]].a)
		vn := nodes[args[2]]
		if vn.kind == .Name && vn.b != 0 && symbols[vn.b].needs_set_flag {
			em_ln("if (", em_flag_name(vn.b), ") {")
			em_ind += 1
			vn2 := vn
			vn2.flags -= {.Maybe_Unbound}
			vv := em_lower_name_plain(vn2)
			vb := em_box(vv, vn.type)
			if !em_is_temp(vb) {
				vb = em_temp(TY_VALUE, vb)
			}
			em_ln("if (!rt_val_is_dummy(", vb, ")) rt_val_setattr(", mv, ", rt_name_c(", emf_c_lit(key), "), ", vb, ");")
			em_ind -= 1
			em_ln("}")
		} else if vn.kind == .Name && vn.d == ATTR_MOD_GLOBAL && vn.b == 0 {
			// Not a compiled module global (e.g. deleted/local walrus name inside a dynamic module init): skip safely.
		} else {
			vv := em_lower(args[2])
			vb := em_box(vv, vn.type)
			if !em_is_temp(vb) {
				vb = em_temp(TY_VALUE, vb)
			}
			em_ln("if (!rt_val_is_dummy(", vb, ")) rt_val_setattr(", mv, ", rt_name_c(", emf_c_lit(key), "), ", vb, ");")
		}
		return "0"
	case .Mod_Star:
		dst_v := em_box(em_lower(args[0]), nodes[args[0]].type)
		src_v := em_box(em_lower(args[1]), nodes[args[1]].type)
		em_ln("rt_mod_star_copy(", dst_v, ", ", src_v, ");")
		return "0"
	case .Mod_Star_Get:
		nm_arg := args[len(args) - 1]
		key := intern_get(nodes[nm_arg].a)
		nmods := len(args) - 1
		b := strings.builder_make(context.temp_allocator)
		strings.write_string(&b, "rt_mod_star_get((rt_val[]){")
		for i in 0 ..< nmods {
			if i > 0 {
				strings.write_string(&b, ", ")
			}
			strings.write_string(&b, em_box(em_lower(args[i]), nodes[args[i]].type))
		}
		fmt.sbprintf(&b, "}}, %d, %s)", nmods, emf_c_lit(key))
		return em_temp(TY_VALUE, strings.to_string(b))
	case .Aiter:
		a0 := em_box(em_lower(args[0]), nodes[args[0]].type)
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_call_method_nm(%s, %s, NULL, 0)", a0, emc_name(em_id_aiter)))
	case .Anext:
		a0 := em_box(em_lower(args[0]), nodes[args[0]].type)
		if len(args) == 2 {
			_ = em_lower(args[1])
		}
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_call_method_nm(%s, %s, NULL, 0)", a0, emc_name(em_id_anext)))
	case .Cell_Del:
		c := em_lower(args[0])
		label := intern_get(nodes[args[1]].a)
		return em_temp(TY_VALUE, fmt.tprintf("rt_cell_del(%s, %s, %d)", em_box(c, nodes[args[0]].type), emf_c_lit(label[1:]), 1 if label[0] == 'f' else 0))
	case .Cell_Set:
		c := em_lower(args[0])
		v := em_lower(args[1])
		return em_temp(TY_VALUE, fmt.tprintf("rt_cell_set(%s, %s)", em_box(c, nodes[args[0]].type), em_box(v, nodes[args[1]].type)))
	case .Format:
		return em_format_call(n)
	case .Type:
		targs := list_get(n.b)
		if n.c != 0 {
			return emc_call_kw(n, "rt_val_class(&rt_type_type)")
		}
		if len(targs) == 3 {
			l0 := em_lower(targs[0])
			l1 := em_lower(targs[1])
			l2 := em_lower(targs[2])
			return em_temp(TY_VALUE, fmt.tprintf("rt_type_call3(%s, %s, %s)", em_box(l0, nodes[targs[0]].type), em_box(l1, nodes[targs[1]].type), em_box(l2, nodes[targs[2]].type)))
		}
		tx := em_lower(targs[0])
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_type(%s)", em_box(tx, nodes[targs[0]].type)))
	case .Issubclass:
		sargs := list_get(n.b)
		sa := em_lower(sargs[0])
		if n.d == 1 {
			// issubclass(c, object): c is a class (else TypeError), and then the answer is true
			sv := em_temp(TY_VALUE, em_box(sa, nodes[sargs[0]].type))
			return em_temp(TY_BOOL, fmt.tprintf("rt_issubclass(%s, %s)", sv, sv))
		}
		sb := em_lower(sargs[1])
		return em_temp(TY_BOOL, fmt.tprintf("rt_issubclass(%s, %s)", em_box(sa, nodes[sargs[0]].type), em_box(sb, nodes[sargs[1]].type)))
	case:
		em_internal(n.pos, "a builtin the emitter does not know")
	}
	return "RT_NONE"
}

// An iterable argument of list/tuple/sum/min/max as a Value atom (a range call becomes a range value).
em_iterable_arg :: proc(i: u32) -> string {
	n := nodes[i]
	if n.kind == .Call && n.builtin == .Range {
		start, stop, step := em_range_args(n)
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_rangep(%s, %s, %s)", start, stop, step))
	}
	if emi_is_iter(i) {
		return em_temp(TY_VALUE, fmt.tprintf("rt_iter_collect(%s)", emi_source(i)))
	}
	v := em_lower(i)
	return em_box(v, n.type)
}

// min(iterable) / max(iterable)
em_minmax_iter :: proc(n: Node, fn: string) -> string {
	it := em_iterable_arg(list_get(n.b)[0])
	r := em_temp(TY_VALUE, fmt.tprintf("%s(%s)", fn, it))
	return em_coerce_atom(r, TY_VALUE, n.type, n.pos)
}

// isinstance(x, T): the checker decided the answer for a plain static type (Call.e: 1 true, 2 false); x is
// evaluated once either way. Otherwise the kinds in the mask (Call.d) are tested on the Value at run time.
em_isinstance :: proc(n: Node) -> string {
	args := list_get(n.b)
	x := em_lower(args[0])
	xt := nodes[args[0]].type
	if n.e == 1 || n.e == 2 {
		if em_is_temp(x) {
			em_ln("(void)", x, ";")
		}
		return "true" if n.e == 1 else "false"
	}
	xv := em_box(x, xt)
	if xv != x {
		xv = em_temp(TY_VALUE, xv)
	}
	if n.d & ISA_DYN != 0 {
		// the type argument is an ordinary value (a variable, type(x), a nested tuple, a literal that is not a type): evaluated after x, tested at run time
		spec := em_lower(args[1])
		return em_temp(TY_BOOL, fmt.tprintf("rt_f3_isinstance(%s, %s)", xv, em_box(spec, nodes[args[1]].type)))
	}
	bits := [12]u32{ISA_INT, ISA_FLOAT, ISA_BOOL, ISA_STR, ISA_LIST, ISA_DICT, ISA_TUPLE, ISA_BYTES, ISA_BYTEARRAY, ISA_MEMVIEW, ISA_NONE, ISA_COMPLEX}
	tags := [12]string{"RT_T_INT", "RT_T_FLOAT", "RT_T_BOOL", "RT_T_STR", "RT_T_LIST", "RT_T_DICT", "RT_T_TUPLE", "RT_T_BYTES", "RT_T_BYTEARRAY", "RT_T_MEMVIEW", "RT_T_NONE", "RT_T_COMPLEX"}
	sb: strings.Builder
	strings.builder_init(&sb, context.temp_allocator)
	for bit, k in bits {
		if n.d & bit != 0 {
			if strings.builder_len(sb) > 0 {
				strings.write_string(&sb, " || ")
			}
			strings.write_string(&sb, fmt.tprintf("rt_val_isinstance_kind(%s, %s)", xv, tags[k]))
		}
	}
	if n.d & ISA_CLASS != 0 {
		emc_isinstance_classes(args[1], xv, &sb)
	}
	if strings.builder_len(sb) == 0 {
		return "false"
	}
	return em_temp(TY_BOOL, strings.to_string(sb))
}

// recv.m(args): a typed receiver calls the runtime's direct entry point; a Value receiver dispatches by name.
em_method_call :: proc(n: Node) -> string {
	callee := nodes[n.a]
	recv := em_lower(callee.a)
	recv_t := nodes[callee.a].type
	if Method(n.d) == .Value_Method && n.e == 1 && n.c != 0 {
		return emc_call_kw(n, fmt.tprintf("rt_val_getattr_ic(%s, %s, %s)", em_box(recv, recv_t), emc_name(callee.b), em_alloc_aic()))
	}
	args := list_get(n.b)
	atoms := make([]string, len(args), context.temp_allocator)
	for arg, k in args {
		atoms[k] = em_lower(arg)
	}
	rk := types[recv_t].kind
	if Method(n.d) == .Value_Method && n.e == 0 && (rk == .Str || rk == .List || rk == .Dict || rk == .Tuple || rk == .Int || rk == .Bool || rk == .Float || rk == .Num || (rk == .Value && n.c != 0)) {
		return em_typed_method_call(n, recv, recv_t, atoms)
	}
	if n.e == 0 && rk != .Value && rk != .Num && rk != .Instance {
		#partial switch Method(n.d) {
		case .List_Append:
			if rk == .List && len(args) == 1 {
				at := nodes[args[0]].type
				if at == TY_INT && ir_is_i64(ir_range_of(args[0])) {
					em_ln("rt_list_append_i64(", recv, ", ", em_i64_val(atoms[0], TY_INT), ");")
				} else if at == TY_INT {
					em_ln("rt_list_append_pint(", recv, ", ", atoms[0], ");")
				} else {
					em_ln("rt_list_append(", recv, ", ", em_box(atoms[0], at), ");")
				}
				return "RT_NONE"
			}
		case .Dict_Keys:
			if rk == .Dict {
				return em_temp(TY_VALUE, fmt.tprintf("rt_dict_keys(%s)", recv))
			}
		case .Dict_Values:
			if rk == .Dict {
				return em_temp(TY_VALUE, fmt.tprintf("rt_dict_values(%s)", recv))
			}
		case .Dict_Items:
			if rk == .Dict {
				return em_temp(TY_VALUE, fmt.tprintf("rt_dict_items(%s)", recv))
			}
		case .Str_Upper:
			if rk == .Str {
				return em_temp(TY_STR, fmt.tprintf("rt_str_upper(%s)", recv))
			}
		case .Str_Lower:
			if rk == .Str {
				return em_temp(TY_STR, fmt.tprintf("rt_str_lower(%s)", recv))
			}
		}
		em_internal(n.pos, "a method call on a receiver of the wrong type")
	}
	boxed := make([]string, len(args), context.temp_allocator)
	for arg, k in args {
		boxed[k] = em_box(atoms[k], nodes[arg].type)
	}
	arr := "NULL"
	if len(args) > 0 {
		arr = em_array(boxed)
	}
	r := em_temp(TY_VALUE, fmt.tprintf("rt_val_call_method_ic(%s, %s, %s, %d, %s)", em_box(recv, recv_t), emc_name(callee.b), arr, len(args), em_alloc_cic()))
	return em_coerce_atom(r, TY_VALUE, n.type, n.pos)
}

em_user_call :: proc(n: Node) -> string {
	if .Bad_Arity in n.flags {
		em_call_fail(n, nil)
		return emc_dummy(n.type)
	}
	callee := nodes[n.a]
	ftype := types[symbols[callee.b].type]
	ptypes := list_get(ftype.b)
	cname := fmt.tprintf("py_%s", intern_get(callee.a))
	if len(ck_insts) > 0 {
		inst := emf_inst_index(callee.b)
		if inst < 0 {
			em_internal(n.pos, "a call of a function that has no instance")
		}
		cname = ck_insts[inst].cname
	}
	atoms := em_bound_atoms(n, ptypes)
	call := fmt.tprintf("%s(%s)", cname, strings.join(atoms, ", ", context.temp_allocator))
	if types[ftype.a].kind == .None {
		em_ln(call, ";")
		return "RT_NONE"
	}
	r := em_temp(ftype.a, call)
	return em_coerce_atom(r, ftype.a, n.type, n.pos)
}

em_write_value :: proc(a: string, t: Type_Id) {
	#partial switch types[t].kind {
	case .Int:
		em_ln("rt_write_pint(", a, ");")
	case .Float:
		em_ln("rt_write_float(", a, ");")
	case .Bool:
		em_ln("rt_write_bool(", a, ");")
	case .Str:
		em_ln("rt_write(", a, ");")
	case .Num:
		em_ln("rt_write_num(", a, ");")
	case .None:
		em_ln("rt_write(RT_STR(\"None\"));")
	case .Value:
		em_ln("rt_write_val(", a, ");")
	case .List, .Dict, .Tuple, .Instance:
		em_ln("rt_write_val(", em_box(a, t), ");")
	case:
		em_internal(0, "print of a value without a type")
	}
}

em_print_sep_end :: proc(kw: u32, val_node: u32, v: string, sep: ^string, end: ^string) {
	if types[nodes[val_node].type].kind == .None {
		return // sep=None / end=None mean the default
	}
	is_sep := kw == u32(Name_Id.Sep)
	out := sep if is_sep else end
	if types[nodes[val_node].type].kind == .Value {
		def_s := "RT_STR(\" \")" if is_sep else "RT_STR(\"\\n\")"
		knm := "sep" if is_sep else "end"
		t := em_temp(TY_STR, def_s)
		em_ln("if (rt_val_is_str(", v, ")) ", t, " = *rt_val_str_ptr(", v, "); else if (!rt_val_is_none(", v, ")) rt_fail(\"TypeError\", \"", knm, " must be None or a string\");")
		out^ = t
		return
	}
	out^ = v
}

// All operands (positional, then keywords) are evaluated before the first write.
em_print :: proc(n: Node) -> string {
	args := list_get(n.b)
	kws := list_get(n.c)
	has_file := false
	has_flush := false
	has_star := false
	for k := 0; k + 1 < len(kws); k += 2 {
		kname := intern_get(kws[k])
		if kname == "file" {
			has_file = true
		} else if kname == "flush" {
			has_flush = true
		}
	}
	for a in args {
		if nodes[a].kind == .Starred {
			has_star = true
		}
	}
	if has_star || has_file || has_flush {
			// print(*xs, ...): the arguments are flattened into a list in evaluation order, then written
			plist := em_temp(TY_LIST, "rt_list_new()")
			for pa in args {
				if nodes[pa].kind == .Starred {
					inner := nodes[pa].a
					x := em_lower(inner)
					em_ln("rt_star_extend(", plist, ", ", em_box(x, nodes[inner].type), ");")
				} else {
					x := em_lower(pa)
					em_ln("rt_list_append(", plist, ", ", em_box(x, nodes[pa].type), ");")
				}
			}
			psep := "RT_STR(\" \")"
			pend := "RT_STR(\"\\n\")"
			pfile := "rt_val_none()"
			pflush := "false"
			for k := 0; k + 1 < len(kws); k += 2 {
				v := em_lower(kws[k + 1])
				kname := intern_get(kws[k])
				if kname == "file" {
					pfile = em_box(v, nodes[kws[k + 1]].type)
					continue
				}
				if kname == "flush" {
					pflush = em_truth(v, nodes[kws[k + 1]].type)
					continue
				}
				em_print_sep_end(kws[k], kws[k + 1], v, &psep, &pend)
			}
			em_ln("rt_print_file(", plist, ", ", psep, ", ", pend, ", ", pfile, ", ", pflush, ");")
			return "RT_NONE"
	}
	atoms := make([]string, len(args), context.temp_allocator)
	for a, k in args {
		atoms[k] = em_lower(a)
	}
	sep := "RT_STR(\" \")"
	end := "RT_STR(\"\\n\")"
	for k := 0; k + 1 < len(kws); k += 2 {
		v := em_lower(kws[k + 1])
		em_print_sep_end(kws[k], kws[k + 1], v, &sep, &end)
	}
	for a, k in atoms {
		if k > 0 {
			em_ln("rt_write(", sep, ");")
		}
		em_write_value(a, nodes[args[k]].type)
	}
	em_ln("rt_write(", end, ");")
	return "RT_NONE"
}

em_minmax :: proc(n: Node, is_max: bool) -> string {
	args := list_get(n.b)
	atoms := make([]string, len(args), context.temp_allocator)
	for a, k in args {
		atoms[k] = em_lower(a)
	}
	if types[n.type].kind == .Value {
		// a Value result (some argument is a Value): the runtime compares by tag, the first of equal arguments wins
		fn := "rt_val_max2" if is_max else "rt_val_min2"
		acc := em_temp(TY_VALUE, em_box(atoms[0], nodes[args[0]].type))
		for k in 1 ..< len(atoms) {
			acc = em_temp(TY_VALUE, fmt.tprintf("%s(%s, %s)", fn, acc, em_box(atoms[k], nodes[args[k]].type)))
		}
		return acc
	}
	as_num := types[n.type].kind == .Num
	first := atoms[0]
	if as_num {
		first = em_to_num(first, nodes[args[0]].type)
	} else if types[n.type].kind == .Int {
		first = em_as_int(first, nodes[args[0]].type)
	}
	res := em_temp(n.type, first)
	sym := ">" if is_max else "<"
	for k in 1 ..< len(atoms) {
		cond: string
		value := atoms[k]
		if as_num {
			value = em_to_num(value, nodes[args[k]].type)
			cond = fmt.tprintf("rt_num_cmp(%s, %s) %s", value, res, "== 1" if is_max else "< 0")
		} else if types[n.type].kind == .Str {
			cond = fmt.tprintf("rt_str_cmp(%s, %s) %s 0", value, res, sym)
		} else if types[n.type].kind == .Int {
			value = em_as_int(value, nodes[args[k]].type)
			cond = fmt.tprintf("%s(%s, %s)", "rt_igt" if is_max else "rt_ilt", value, res)
		} else if types[n.type].kind == .Bool {
			// later > current is `later && !current` (a direct `false > t` draws a clang warning)
			cond = fmt.tprintf("%s && !%s", value, res) if is_max else fmt.tprintf("!%s && %s", value, res)
		} else {
			cond = fmt.tprintf("%s %s %s", value, sym, res)
		}
		em_ln("if (", cond, ") {")
		em_ind += 1
		em_ln(res, " = ", value, ";")
		em_ind -= 1
		em_ln("}")
	}
	return res
}

Em_Ctx_Kind :: enum {
	Loop,
	Try_Body, // inside the body of a try with handlers: frame t<id> is pushed
	Handler, // inside a handler body: rt_handled holds the exception, frame t<id> saved the previous one
	Fin, // inside the protected region of a try/finally: frame f<id> is pushed
	Fin_Body, // inside a finally body: rt_handled was saved in fh<id>
}

Em_Ctx :: struct {
	kind: Em_Ctx_Kind,
	id:   int,
	lab:  int, // Handler, in a generator: the id of the resume label of the clause body
	uses: [3]bool, // Fin: a break / continue / return leaves the region (indexed by Em_Action)
}

Em_Action :: enum {
	Break,
	Continue,
	Return,
}

// Does the statement list hold a `try` (so that the C function calls setjmp and its locals must be volatile)?
em_has_try :: proc(ref: u32) -> bool {
	for s in list_get(ref) {
		nd := nodes[s]
		#partial switch nd.kind {
		case .Try:
			return true
		case .If:
			if em_has_try(nd.b) || em_has_try(nd.c) {
				return true
			}
		case .While:
			if em_has_try(nd.b) {
				return true
			}
		case .For:
			if em_has_try(nd.c) {
				return true
			}
		}
	}
	return false
}

// Is a `try` region open around the statement being emitted?
em_ctx_in_try :: proc() -> bool {
	for c in em_ctx {
		if c.kind != .Loop {
			return true
		}
	}
	return false
}

// `break` / `continue` / `return rv` (rv: an atom, "" for none): leave the try regions between here and the target. Frames are popped,
// the handled exception is restored; a `finally` takes over: its region records the action and jumps to its body, which re-issues the
// action when it has run (em_try).
em_leave :: proc(action: Em_Action, rv: string) {
	for k := len(em_ctx) - 1; k >= 0; k -= 1 {
		c := em_ctx[k]
		switch c.kind {
		case .Loop:
			if action != .Return {
				em_ln("break;" if action == .Break else "continue;")
				return
			}
		case .Try_Body:
			em_ln(fmt.tprintf("rt_try_pop(&t%d);", c.id))
		case .Handler:
			em_ln(fmt.tprintf("rt_handler_exit(&t%d);", c.id))
		case .Fin_Body:
			em_ln(fmt.tprintf("rt_handled = fh%d;", c.id))
		case .Fin:
			em_ln(fmt.tprintf("rt_try_pop(&f%d);", c.id))
			if action == .Return && rv != "" {
				em_ln(fmt.tprintf("fr%d = %s;", c.id, rv))
			}
			em_ln(fmt.tprintf("fs%d = %d;", c.id, int(action) + 2))
			em_ln(fmt.tprintf("goto fin%d;", c.id))
			em_ctx[k].uses[int(action)] = true
			return
		}
	}
	if em_gen.active {
		em_ln("*out = ", rv if rv != "" else "rt_val_none()", ";")
		if em_use_mod_frames {
			em_ln("rt_mod_frame_pop();")
		}
		em_ln("rt_leave();")
		em_ln("return 0;")
		return
	}
	if !em_cur_func_leaf {
		if em_use_mod_frames {
			em_ln("rt_mod_frame_pop();")
		}
		em_ln("rt_leave();")
	}
	if rv == "" {
		em_ln("return;")
	} else {
		em_ln("return ", rv, ";")
	}
}

// `return` inside a try region: the value is computed first (it is part of the protected code), then the regions are left.
em_return_in_try :: proc(n: Node) {
	rv := ""
	if n.a == 0 {
		if types[em_ret].kind == .Value {
			rv = "rt_val_none()"
		}
	} else {
		v := em_lower(n.a)
		vt := nodes[n.a].type
		if !(types[vt].kind == .None && types[em_ret].kind == .None) {
			rv = em_temp(em_ret, em_coerce(v, vt, em_ret, n.pos))
		}
	}
	em_leave(.Return, rv)
}

// try / except / else / finally. With handlers (em_try_except):
//     rt_try t; rt_try_push(&t);
//     if (RT_SETJMP(t.jb) == 0) { body; rt_try_pop(&t); else-body } else { exc = rt_try_caught(&t); <handler chain> }
// The handler chain tests each `except` in turn; no match re-raises. With a finally list the whole thing runs inside a second frame f:
// an exception, or a break / continue / return that leaves the region, sets the pending action fs and arrives at the finally body.
em_try :: proc(n: Node) {
	em_tmp += 1
	id := em_tmp
	if n.d == 0 {
		em_try_except(n, id)
		return
	}
	ret_val := em_ret != TY_INVALID && types[em_ret].kind != .None
	if em_gen.active {
		em_ln(fmt.tprintf("/*GENLABEL %d*/", id))
	}
	em_ln("{")
	em_ind += 1
	em_ln(fmt.tprintf("rt_try f%d;", id))
	em_ln(fmt.tprintf("volatile int fs%d = 0;", id))
	em_ln(fmt.tprintf("volatile rt_val fe%d = rt_val_none();", id))
	if ret_val {
		em_ln(em_cdecl(em_c_type(em_ret), fmt.tprintf("volatile fr%d", id)), " = ", em_zero(em_ret), ";")
		em_ln(fmt.tprintf("(void)fr%d;", id))
	}
	em_ln(fmt.tprintf("rt_try_push(&f%d);", id))
	em_ln(fmt.tprintf("if (RT_SETJMP(f%d.jb) == 0) {{", id))
	em_ind += 1
	if em_gen.active {
		em_ln(fmt.tprintf("/*GENDISPATCH %d*/", id))
	}
	append(&em_ctx, Em_Ctx{kind = .Fin, id = id})
	if n.b != 0 {
		em_tmp += 1
		em_try_except(n, em_tmp)
	} else {
		em_block(n.a)
	}
	ctx := pop(&em_ctx)
	em_ln(fmt.tprintf("rt_try_pop(&f%d);", id))
	em_ind -= 1
	em_ln("} else {")
	em_ind += 1
	em_ln(fmt.tprintf("fe%d = rt_try_caught(&f%d);", id, id))
	em_ln(fmt.tprintf("fs%d = 1;", id))
	em_ind -= 1
	em_ln("}")
	if ctx.uses[0] || ctx.uses[1] || ctx.uses[2] {
		em_ln(fmt.tprintf("fin%d: ;", id))
	}
	em_ln("{")
	em_ind += 1
	em_ln(fmt.tprintf("rt_val fh%d = rt_handled;", id))
	em_ln(fmt.tprintf("if (fs%d == 1) {{ rt_handled = fe%d; }}", id, id))
	if em_gen.active {
		em_ln(fmt.tprintf("/*GENFLABEL %d*/", id))
	}
	append(&em_ctx, Em_Ctx{kind = .Fin_Body, id = id})
	em_block(n.d)
	pop(&em_ctx)
	em_ln(fmt.tprintf("rt_handled = fh%d;", id))
	em_ind -= 1
	em_ln("}")
	em_ln(fmt.tprintf("if (fs%d == 1) {{ rt_raise_again(fe%d); }}", id, id))
	rv := fmt.tprintf("fr%d", id) if ret_val else ""
	for action in Em_Action {
		if !ctx.uses[int(action)] {
			continue
		}
		em_ln(fmt.tprintf("if (fs%d == %d) {{", id, int(action) + 2))
		em_ind += 1
		em_leave(action, rv if action == .Return else "")
		em_ind -= 1
		em_ln("}")
	}
	em_ind -= 1
	em_ln("}")
}

em_try_except :: proc(n: Node, id: int) {
	if em_gen.active {
		em_ln(fmt.tprintf("/*GENLABEL %d*/", id))
	}
	em_ln("{")
	em_ind += 1
	em_ln(fmt.tprintf("rt_try t%d;", id))
	em_ln(fmt.tprintf("rt_try_push(&t%d);", id))
	em_ln(fmt.tprintf("if (RT_SETJMP(t%d.jb) == 0) {{", id))
	em_ind += 1
	if em_gen.active {
		em_ln(fmt.tprintf("/*GENDISPATCH %d*/", id))
	}
	append(&em_ctx, Em_Ctx{kind = .Try_Body, id = id})
	em_block(n.a)
	pop(&em_ctx)
	em_ln(fmt.tprintf("rt_try_pop(&t%d);", id))
	em_block(n.c)
	em_ind -= 1
	em_ln("} else {")
	em_ind += 1
	em_ln(fmt.tprintf("rt_val volatile ex%d = rt_try_caught(&t%d);", id, id))
	em_handlers(list_get(n.b), 0, id)
	em_ind -= 1
	em_ln("}")
	em_ind -= 1
	em_ln("}")
}

// The handler chain: `except T` tests the exception, a bare `except:` takes everything, the end of the chain re-raises.
em_handlers :: proc(hs: []u32, k: int, id: int) {
	if k >= len(hs) {
		em_ln(fmt.tprintf("rt_raise_again(ex%d);", id))
		return
	}
	h := nodes[hs[k]]
	if h.a == 0 {
		em_handler_body(h, id)
		return
	}
	te := nodes[h.a]
	cond: string
	if te.kind == .Name && te.b != 0 && symbols[te.b].kind == .Builtin && symbols[te.b].builtin == .Exc_Class {
		cond = fmt.tprintf("rt_exc_match(ex%d, &rt_exc_%s)", id, em_exc_cname(intern_get(te.a)))
	} else {
		v := em_lower(h.a)
		cond = fmt.tprintf("rt_exc_match_val(ex%d, %s)", id, em_box(v, te.type))
	}
	em_ln("if (", cond, ") {")
	em_ind += 1
	em_handler_body(h, id)
	em_ind -= 1
	em_ln("} else {")
	em_ind += 1
	em_handlers(hs, k + 1, id)
	em_ind -= 1
	em_ln("}")
}

em_handler_body :: proc(h: Node, id: int) {
	em_ln(fmt.tprintf("rt_handler_enter(ex%d);", id))
	lab := 0
	if em_gen.active {
		em_tmp += 1
		lab = em_tmp
		em_ln(fmt.tprintf("/*GENHLABEL %d*/", lab))
	}
	append(&em_ctx, Em_Ctx{kind = .Handler, id = id, lab = lab})
	em_block(h.c)
	pop(&em_ctx)
	em_ln(fmt.tprintf("rt_handler_exit(&t%d);", id))
}

// raise / raise X / raise X from Y
em_raise :: proc(n: Node) {
	if n.a == 0 {
		em_ln("rt_reraise();")
		return
	}
	v := em_box(em_lower(n.a), nodes[n.a].type)
	if n.b == 0 {
		em_ln("rt_raise_val(", v, ");")
		return
	}
	c := em_box(em_lower(n.b), nodes[n.b].type)
	em_ln("rt_raise_from(", v, ", ", c, ");")
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

em_block :: proc(ref: u32) {
	stmts := list_get(ref)
	i := 0
	for i < len(stmts) {
		if pr_skip_stmts[stmts[i]] {
			i += 1
			continue
		}
		if batch_end := em_try_mod_set_batch(stmts, i); batch_end > i {
			i = batch_end
			continue
		}
		s := stmts[i]
		em_stmt(s)
		i += 1
	}
}

// Batch consecutive `__canopy_mod_set(m, "name", global)` statements into one static const descriptor table
// + `rt_mod_export_apply` call, shrinking py___canopy_getmod_* functions dramatically.
em_try_mod_set_batch :: proc(stmts: []u32, start: int) -> int {
	Mod_Exp :: struct {
		key:  string,
		ptr:  string,
		flag: string,
		kind: u8,
	}
	m_sym := u32(0)
	m_node := u32(0)
	exps := make([dynamic]Mod_Exp, 0, 16, context.temp_allocator)
	j := start
	for j < len(stmts) {
		if pr_skip_stmts[stmts[j]] {
			break
		}
		st := nodes[stmts[j]]
		if st.kind != .Expr_Stmt {
			break
		}
		call := nodes[st.a]
		if call.kind != .Call || call.builtin != .Mod_Set {
			break
		}
		args := list_get(call.b)
		if len(args) != 3 {
			break
		}
		mn := nodes[args[0]]
		if mn.kind != .Name || mn.b == 0 || types[mn.type].kind != .Value || .Maybe_Unbound in mn.flags {
			break
		}
		if m_sym == 0 {
			m_sym = mn.b
			m_node = args[0]
		} else if mn.b != m_sym {
			break
		}
		vn := nodes[args[2]]
		if vn.kind == .Name && vn.d == ATTR_MOD_GLOBAL && vn.b == 0 {
			j += 1
			continue
		}
		if vn.kind != .Name || vn.b == 0 || symbols[vn.b].kind != .Global || vn.a == u32(Name_Id.Dunder_Name) {
			break
		}
		kind: u8 = 255
		#partial switch types[vn.type].kind {
		case .Value, .Num: kind = 0
		case .List:        kind = 1
		case .Dict:        kind = 2
		case .Tuple:       kind = 3
		case .Str:         kind = 4
		case .Int:         kind = 5
		case .Float:       kind = 6
		case .Bool:        kind = 7
		}
		if kind == 255 {
			break
		}
		flag := fmt.tprintf("&%s", em_flag_name(vn.b)) if symbols[vn.b].needs_set_flag else "NULL"
		append(&exps, Mod_Exp{
			key  = intern_get(nodes[args[1]].a),
			ptr  = fmt.tprintf("&py_%s", intern_get(vn.a)),
			flag = flag,
			kind = kind,
		})
		j += 1
	}
	if len(exps) < 2 {
		return start
	}
	mv := em_name(nodes[m_node])
	em_tmp += 1
	tname := em_fmt_int("t", em_tmp)
	em_ln(fmt.tprintf("static const rt_mod_export %s[%d] = {{", tname, len(exps)))
	em_ind += 1
	for e in exps {
		em_ln(fmt.tprintf("{{ %s, %s, %s, %d }},", emf_c_lit(e.key), e.ptr, e.flag, e.kind))
	}
	em_ind -= 1
	em_ln("};")
	em_ln(fmt.tprintf("rt_mod_export_apply(%s, %s, %d);", mv, tname, len(exps)))
	return j
}

em_stmt :: proc(i: u32) {
	n := nodes[i]
	if emf_rt_stmt(i) {
		return
	}
	#partial switch n.kind {
	case .Expr_Stmt:
		#partial switch nodes[n.a].kind {
		case .Str_Lit, .Int_Lit, .Float_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit:
			return
		}
		v := em_lower(n.a)
		if em_is_temp(v) {
			em_ln("(void)", v, ";")
		}
	case .Assign:
		em_append_target = em_append_pattern(n)
		v := em_lower(n.b)
		em_append_target = ""
		em_append_last = ""
		vt := nodes[n.b].type
		if n.c != 0 && strings.has_prefix(v, "py_") {
			v = em_temp(vt, v) // chained assignment: the value is evaluated once
		}
		em_store_target(n.a, v, vt)
		if n.c != 0 {
			for target in list_get(n.c) {
				em_store_target(target, v, vt)
			}
		}
	case .Ann_Assign:
		if n.c != 0 {
			v := em_lower(n.c)
			em_store(n.a, v, nodes[n.c].type)
		}
	case .Aug_Assign:
		em_aug_assign(n)
	case .Del:
		em_del(n)
	case .Import, .Import_From:
		// `from typing import Union, Optional`: the names live only in annotations, no code
	case .Class_Def:
		emc_class_stmt(n)
		if (symbols[classes[n.c].sym].glob & GLOB_READ != 0) && (em_has_globals_call || em_post_native_mods["_eval"]) {
			em_ln("rt_globals_register_class(", emf_c_lit(intern_get(classes[n.c].name)), ", &cls_", emc_cls(n.c), "_desc);")
		}
	case .If:
		c := em_cond(n.a)
		em_ln("if (", em_strip(c), ") {")
		em_if_tail(n)
	case .While:
		append(&em_ctx, Em_Ctx{kind = .Loop})
		em_while(n)
		pop(&em_ctx)
	case .For:
		append(&em_ctx, Em_Ctx{kind = .Loop})
		em_for(n)
		pop(&em_ctx)
	case .Break:
		em_leave(.Break, "")
	case .Continue:
		em_leave(.Continue, "")
	case .Pass:
	case .Return:
		if em_ctx_in_try() {
			em_return_in_try(n)
			return
		}
		if em_gen.active {
			emg_return(n)
			return
		}
		if n.a == 0 {
			if !em_cur_func_leaf {
				if em_use_mod_frames {
					em_ln("rt_mod_frame_pop();")
				}
				em_ln("rt_leave();")
			}
			if types[em_ret].kind == .Value {
				em_ln("return rt_val_none();")
			} else {
				em_ln("return;")
			}
			return
		}
		v := em_lower(n.a)
		vt := nodes[n.a].type
		if !em_cur_func_leaf {
			if em_use_mod_frames {
				em_ln("rt_mod_frame_pop();")
			}
			em_ln("rt_leave();")
		}
		if types[vt].kind == .None && types[em_ret].kind == .None {
			em_ln("return;")
		} else {
			em_ln("return ", em_coerce(v, vt, em_ret, n.pos), ";")
		}
	case .Assert:
		em_assert(n)
	case .Try:
		em_try(n)
	case .Raise:
		em_raise(n)
	case:
		em_internal(n.pos, "this statement is not supported yet by the emitter")
	}
}

// Assignment to one target: a name, or an item of a list / dict / Value. The value was evaluated first (as in
// Python); the object and the index of a subscript target are evaluated now, in that order.
em_store_target :: proc(target: u32, v: string, vt: Type_Id) {
	tn := nodes[target]
	#partial switch tn.kind {
	case .Name:
		em_store(target, v, vt)
	case .Subscript:
		if tn.c == GLOBALS_ACCESS {
			key := em_lower(tn.b)
			em_ln("rt_globals_setitem(", em_box(key, nodes[tn.b].type), ", ", em_box(v, vt), ");")
			return
		}
		if nodes[tn.b].kind == .Slice {
			em_slice_store(tn, v, vt)
			return
		}
		obj := em_lower(tn.a)
		idx := em_lower(tn.b)
		em_index_store(obj, nodes[tn.a].type, idx, nodes[tn.b].type, v, vt, ir_range_of(tn.b))
	case .Attribute:
		emc_attr_store(target, v, vt)
	case:
		em_internal(tn.pos, "this assignment target is not supported yet by the emitter")
	}
}

// `target op= value`. A subscript target evaluates its object and index once, loads the item, updates it and
// stores it back.
em_aug_assign :: proc(n: Node) {
	tn := nodes[n.a]
	if tn.kind == .Subscript && tn.c == GLOBALS_ACCESS {
		key := em_lower(tn.b)
		bk := em_box(key, nodes[tn.b].type)
		cur := em_temp(TY_VALUE, fmt.tprintf("rt_globals_getitem(%s)", bk))
		v := em_lower(n.b)
		em_aug_update(n, cur, TY_VALUE, v, nodes[n.b].type)
		em_ln("rt_globals_setitem(", bk, ", ", cur, ");")
		return
	}
	if tn.kind == .Subscript {
		if nodes[tn.b].kind == .Slice {
			em_slice_aug(n, tn)
			return
		}
		obj := em_lower(tn.a)
		ot := nodes[tn.a].type
		idx := em_lower(tn.b)
		it := nodes[tn.b].type
		ir := ir_range_of(tn.b)
		cur, ct := em_index_load(obj, ot, idx, it, ir)
		v := em_lower(n.b)
		em_aug_update(n, cur, ct, v, nodes[n.b].type)
		em_index_store(obj, ot, idx, it, cur, ct, ir)
		return
	}
	if tn.kind == .Attribute {
		emc_attr_aug(n)
		return
	}
	if .Maybe_Unbound in tn.flags {
		em_unbound_check(tn)
	}
	v := em_lower(n.b)
	name := em_name(tn)
	nt := em_name_type(n.a)
	em_aug_update(n, name, nt, v, nodes[n.b].type)
	if tn.b != 0 && symbols[tn.b].kind == .Global {
		#partial switch types[nt].kind {
		case .None, .Bool, .Float:
		case:
			em_emit_mod_dirty(split_tag_owner(name), name, nt)
		}
	}
}

// The plain operator of `cur op= v`, stored back into cur. When an operand is a Value, the TypeError of an unsupported pair says `op=`, as
// CPython's does for an augmented assignment: rt_aug_set and rt_aug_clear (runtime/rt_val.inc) mark the operands around the operator.
em_aug_op :: proc(n: Node, cur: string, ct: Type_Id, v: string, vt: Type_Id) {
	value_op := types[ct].kind == .Value || types[vt].kind == .Value
	if value_op {
		em_ln("rt_aug_set(", em_box(cur, ct), ", ", em_box(v, vt), ");")
	}
	lr := ir_range_of(n.a) if nodes[n.a].kind == .Name else IR_TOP
	r := em_binop(n.op, cur, ct, v, vt, n.type, lr, ir_range_of(n.b))
	em_ln(cur, " = ", em_coerce(r, n.type, ct, n.pos), ";")
	if value_op {
		em_ln("rt_aug_clear();")
	}
}

// cur op= v, where cur is an assignable C expression of static type ct. `+=` and `*=` on a list update the
// list in place (an alias sees the change); a Value decides by its tag at run time.
em_aug_update :: proc(n: Node, cur: string, ct: Type_Id, v: string, vt: Type_Id) {
	em_append_aug = n.op == .Add
	defer em_append_aug = false
	ck := types[ct].kind
	if n.op == .Add && ck == .List {
		em_ln("rt_list_extend(", cur, ", ", em_box(v, vt), ");")
		return
	}
	repeat_ok := em_is_intlike(vt) || types[vt].kind == .Value
	if n.op == .Bit_Or && ck == .Dict {
		// a dict is updated in place with dict.update(x); a non-iterable operand raises CPython's TypeError
		em_ln("(void)rt_val_dict_ior(rt_val_dict(", cur, "), ", em_box(v, vt), ");")
		return
	}
	if ck == .Value && (n.op == .Bit_Or || n.op == .Bit_And || n.op == .Sub || n.op == .Bit_Xor) {
		// a set is updated in place (an alias sees the change); any other Value takes the plain operator
		fn := "rt_val_ior"
		#partial switch n.op {
		case .Bit_And:
			fn = "rt_val_iand"
		case .Sub:
			fn = "rt_val_isub"
		case .Bit_Xor:
			fn = "rt_val_ixor"
		}
		em_ln("rt_aug_set(", cur, ", ", em_box(v, vt), ");")
		em_ln(cur, " = ", fn, "(", cur, ", ", em_box(v, vt), ");")
		em_ln("rt_aug_clear();")
		return
	}
	if n.op == .Mat_Mul && ck == .Value {
		// the instance's __imatmul__ first, else the plain operator
		em_ln(cur, " = rt_val_imatmul(", cur, ", ", em_box(v, vt), ");")
		return
	}
	if n.op == .Mul && ck == .List && repeat_ok {
		em_aug_repeat(cur, v, vt)
		return
	}
	if (n.op == .Add || (n.op == .Mul && repeat_ok)) && ck == .Value {
		if n.op == .Add {
			if vt == TY_VALUE || vt == TY_NUM {
				em_ln("if (rt_val_both_int(", cur, ", ", v, ")) {")
				em_ind += 1
				em_ln(cur, " = rt_val_int(rt_val_i48(", cur, ") + rt_val_i48(", v, "));")
				em_ind -= 1
				em_ln("} else if (rt_val_is_list(", cur, ")) {")
			} else if vt == TY_INT {
				em_ln("if (rt_val_is_int(", cur, ")) {")
				em_ind += 1
				em_ln(cur, " = rt_pint_to_val(", em_ifn("rt_iadd"), "(rt_pi(rt_val_i48(", cur, ")), ", v, "));")
				em_ind -= 1
				em_ln("} else if (rt_val_is_list(", cur, ")) {")
			} else {
				em_ln("if (rt_val_is_list(", cur, ")) {")
			}
			em_ind += 1
			em_ln("rt_list_extend(rt_val_list_ptr(", cur, "), ", em_box(v, vt), ");")
		} else {
			em_ln("if (rt_val_is_list(", cur, ")) {")
			em_ind += 1
			em_aug_repeat(fmt.tprintf("rt_val_list_ptr(%s)", cur), v, vt)
		}
		em_ind -= 1
		em_ln("} else {")
		em_ind += 1
		em_aug_op(n, cur, ct, v, vt)
		em_ind -= 1
		em_ln("}")
		return
	}
	em_aug_op(n, cur, ct, v, vt)
}

// list *= count, in place: the repeated copy is built first, then the list is cleared and refilled.
em_aug_repeat :: proc(list: string, v: string, vt: Type_Id) {
	r := em_temp(TY_LIST, fmt.tprintf("rt_list_repeat(%s, %s)", list, em_count_from(v, vt)))
	em_ln(list, "->len = 0;")
	em_ln("rt_list_extend(", list, ", rt_val_list(", r, "));")
}

// del a[i], b[j], ...: each target is evaluated and deleted in order.
em_del :: proc(n: Node) {
	for target in list_get(n.a) {
		tn := nodes[target]
		if tn.kind == .Name {
			em_del_name(tn)
			continue
		}
		if tn.kind == .Attribute {
			emc_attr_del(tn)
			continue
		}
		if tn.kind != .Subscript {
			em_internal(tn.pos, "del of something other than an item")
		}
		if tn.c == GLOBALS_ACCESS {
			key := em_lower(tn.b)
			em_ln("rt_globals_delitem(", em_box(key, nodes[tn.b].type), ");")
			continue
		}
		if nodes[tn.b].kind == .Slice {
			em_slice_del(tn)
			continue
		}
		obj := em_lower(tn.a)
		idx := em_lower(tn.b)
		em_index_delete(obj, nodes[tn.a].type, idx, nodes[tn.b].type)
	}
}

// After the `if (...) {` line: body, then `else if` chains where the condition needs no statements.
em_if_tail :: proc(first: Node) {
	cur := first
	for {
		em_ind += 1
		em_block(cur.b)
		em_ind -= 1
		if cur.c == 0 {
			em_ln("}")
			return
		}
		els := list_get(cur.c)
		if len(els) == 1 && nodes[els[0]].kind == .If {
			inner := nodes[els[0]]
			mark := len(em_out.buf)
			em_ln("} else {")
			em_ind += 1
			after := len(em_out.buf)
			c := em_cond(inner.a)
			if len(em_out.buf) == after {
				// no statements needed for the condition: `} else if (c) {`
				em_ind -= 1
				resize(&em_out.buf, mark)
				em_ln("} else if (", em_strip(c), ") {")
				cur = inner
				continue
			}
			em_ln("if (", em_strip(c), ") {")
			em_if_tail(inner)
			em_ind -= 1
			em_ln("}")
			return
		}
		em_ln("} else {")
		em_ind += 1
		em_block(cur.c)
		em_ind -= 1
		em_ln("}")
		return
	}
}

// A condition that needs statements becomes `while (1) { <stmts>; if (!c) { break; } body }`.
em_while :: proc(n: Node) {
	mark := len(em_out.buf)
	em_ln("while (1) {")
	em_ind += 1
	after := len(em_out.buf)
	c := em_cond(n.a)
	if len(em_out.buf) == after {
		em_ind -= 1
		resize(&em_out.buf, mark)
		em_ln("while (", em_strip(c), ") {")
		em_ind += 1
	} else {
		em_ln("if (", em_negate(c), ") {")
		em_ind += 1
		em_ln("break;")
		em_ind -= 1
		em_ln("}")
	}
	if native_thread_used || ck_eval_globals {
		em_ln("if (rt_mt_is_active()) { RT_ATOMIC_FENCE_ACQ(); rt_gc_safepoint(); }")
	}
	em_block(n.b)
	em_ind -= 1
	em_ln("}")
}


em_for_list_int_sum :: proc(n: Node) -> bool {
	if types[nodes[n.b].type].kind != .List {
		return false
	}
	tn := nodes[n.a]
	if tn.kind != .Name || tn.b == 0 {
		return false
	}
	xk := symbols[tn.b].kind
	if xk != .Local && xk != .Param {
		return false
	}
	stmts := list_get(n.c)
	if len(stmts) != 1 {
		return false
	}
	st := nodes[stmts[0]]
	if st.kind != .Aug_Assign || st.op != .Add || .Rt_Error in st.flags {
		return false
	}
	lhs := nodes[st.a]
	rhs := nodes[st.b]
	if lhs.kind != .Name || lhs.b == 0 || rhs.kind != .Name || rhs.b != tn.b || lhs.b == tn.b {
		return false
	}
	if .Maybe_Unbound in lhs.flags {
		return false
	}
	lk := symbols[lhs.b].kind
	if lk != .Local && lk != .Param {
		return false
	}
	acc_t := em_name_type(st.a)
	acc_k := types[acc_t].kind
	if acc_k != .Value && acc_k != .Int && !(acc_k == .Num && (types[acc_t].a & NUM_INT) != 0) {
		return false
	}
	xt := em_name_type(n.a)
	xk_t := types[xt].kind
	if xk_t != .Value && xk_t != .Int && !(xk_t == .Num && (types[xt].a & NUM_INT) != 0) {
		return false
	}
	lv := em_lower(n.b)
	if !em_is_temp(lv) {
		lv = em_temp(TY_LIST, lv)
	}
	acc_name := em_name(lhs)
	if acc_k == .Int {
		em_ln("if (", lv, "->kind == RT_LIST_INT && ", lv, "->len > 0) {")
	} else {
		em_ln("if (", lv, "->kind == RT_LIST_INT && ", lv, "->len > 0 && (rt_val_is_int(", acc_name, ") || rt_val_is_big(", acc_name, ") || rt_val_is_bool(", acc_name, "))) {")
	}
	em_ind += 1
	init_acc := acc_name if acc_k == .Int else fmt.tprintf("rt_val_to_pint(%s)", acc_name)
	sum_tmp := em_temp(TY_INT, fmt.tprintf("rt_list_sum_i64(%s, %s->u.i, %s->len)", init_acc, lv, lv))
	em_store(n.a, fmt.tprintf("rt_pi(%s->u.i[%s->len - 1])", lv, lv), TY_INT)
	em_store(st.a, sum_tmp, TY_INT)
	em_ind -= 1
	em_ln("} else {")
	em_ind += 1
	em_tmp += 1
	k := fmt.tprintf("t%d", em_tmp)
	em_ln("for (", "volatile " if em_vol_temps else "", "rt_int ", k, " = 0; ", k, " < ", lv, "->len; ", k, "++) {")
	em_ind += 1
	em_store(n.a, fmt.tprintf("rt_list_item(%s, %s)", lv, k), TY_VALUE)
	em_block(n.c)
	em_ind -= 1
	em_ln("}")
	em_ind -= 1
	em_ln("}")
	return true
}

em_for :: proc(n: Node) {
	if em_gen.active {
		glp := emg_loop_open(n.b)
		em_store(n.a, glp.elem, glp.elem_type)
		em_block(n.c)
		em_loop_close()
		return
	}
	if emi_for_unpacked(n) {
		return
	}
	if em_for_list_int_sum(n) {
		return
	}
	lp := em_loop_open(n.b)
	em_store(n.a, lp.elem, lp.elem_type)
	em_block(n.c)
	em_loop_close()
}

// ---------------------------------------------------------------------------
// Classes and instances (milestone 2, round 2: items 2 and 7).
// See 'Checker output contract: classes (milestone 2)' in src/checker.odin and the data layout contract in runtime/rt.h.
//   struct cls_<C> { rt_obj hdr; rt_val f_<field>...; uint8_t has_<field>...; }   one per class
//   rt_class cls_<C>_desc (not static: nothing may call it unused), static cls_<C>_fields/_slots/_cattrs   the descriptor and its tables
//   static struct cls_<C> *cls_<C>_cast(rt_val v)                                  checked Value -> instance; defined at the end of the file, and only for the classes the code casts to (see em_cast_used)
//   py_<C>_<m>(struct cls_<C> *self, ...)                                          one C function per method
//   py_<C>_<m>__thunk / __fn / __pn / __dflt                                       the dynamic calling convention of a method
// ---------------------------------------------------------------------------

emc_cnames: [dynamic]string // the C name of every method; index = cmethods index (0 is unused)

EMC_SUFFIXES :: [5]string{"", "__fn", "__pn", "__dflt", "__thunk"}

emc_cls :: proc(cid: u32) -> string {
	return intern_get(classes[cid].name)
}

emc_free :: proc(taken: ^map[string]bool, name: string) -> bool {
	for suffix in EMC_SUFFIXES {
		if taken^[fmt.tprintf("%s%s", name, suffix)] {
			return false
		}
	}
	return true
}

emc_reserve :: proc(taken: ^map[string]bool, name: string) {
	for suffix in EMC_SUFFIXES {
		taken^[fmt.tprintf("%s%s", name, suffix)] = true
	}
}

// The C name of every method: py_<Class>_<method>, with trailing underscores when it would collide with a global,
// a function instance or another method (or one of their __fn / __thunk ... companions).
emc_prepare :: proc() {
	clear(&emc_cnames)
	append(&emc_cnames, "")
	if len(cmethods) <= 1 {
		return
	}
	taken := make(map[string]bool, 64, context.temp_allocator)
	for s, sid in symbols {
		if s.kind == .Global {
			taken[fmt.tprintf("py_%s", intern_get(s.name))] = true
			taken[fmt.tprintf("py_%s_set", intern_get(s.name))] = true
			if s.needs_set_flag {
				taken[em_flag_name(u32(sid))] = true
			}
		}
	}
	for inst in ck_insts {
		emc_reserve(&taken, inst.cname)
	}
	for k in 1 ..< len(cmethods) {
		cm := cmethods[k]
		name := fmt.tprintf("py_%s_%s", emc_cls(cm.cls), intern_get(cm.name))
		for !emc_free(&taken, name) {
			name = fmt.tprintf("%s_", name)
		}
		emc_reserve(&taken, name)
		append(&emc_cnames, strings.clone(name, vmem.arena_allocator(&c_arena)))
	}
	free_all(context.temp_allocator)
}

// The parameter names of a Func_Def node (the receiver of a method included).
emc_param_names :: proc(fn: u32) -> []string {
	params := list_get(nodes[fn].b)
	out := make([]string, len(params) / 3, context.temp_allocator)
	for k in 0 ..< len(out) {
		out[k] = intern_get(params[3 * k])
	}
	return out
}

// A zero value of type t for a node whose result is never used (after a call that raises).
emc_dummy :: proc(t: Type_Id) -> string {
	if types[t].kind == .None {
		return "RT_NONE"
	}
	v := em_temp(t, em_zero(t))
	em_ln("(void)", v, ";")
	return v
}


// ---- declarations: structs, descriptors, records of the methods ----

emc_decls :: proc() {
	for cid in 0 ..< len(classes) {
		if !em_cls_live[cid] {
			continue
		}
		emc_decl_class(u32(cid))
		free_all(context.temp_allocator)
	}
}

// The checked Value -> instance helper of class `cid`, a plain static function: emit_c defines it only for the classes whose helper is called
// (clang rejects an unused static function under -Wall -Werror, and silencing it with an attribute would be a compiler extension).
emc_cast_def :: proc(cid: u32) -> string {
	ci := classes[cid]
	cls := emc_cls(cid)
	st := strings.concatenate({"struct cls_", cls}, context.temp_allocator)
	return strings.concatenate(
		{
			"static ", st, " *cls_", cls, "_cast(rt_val v) {\n",
			"    if (!rt_val_is_obj(v) || rt_val_obj_ptr(v)->cls != &cls_", cls, "_desc) {\n",
			"        rt_str got = rt_val_type_name(v);\n",
			"        rt_fail_fmt(\"TypeError\", \"expected ", intern_get(ci.display_name), ", got %.*s\", (int)got.len, got.p);\n",
			"    }\n",
			"    return (", st, " *)rt_val_obj_ptr(v);\n",
			"}\n",
		},
		context.temp_allocator,
	)
}

emc_decl_class :: proc(cid: u32) {
	ci := classes[cid]
	cls := emc_cls(cid)
	display := intern_get(ci.display_name)
	st := fmt.tprintf("struct cls_%s", cls)
	em_ln(st, " {")
	em_ind = 1
	em_ln("rt_obj hdr;")
	if native_struct := native_struct_of(int(cid)); native_struct != "" {
		em_ln("unsigned char native_base[sizeof(", native_struct, ") - sizeof(rt_obj)];")
	}
	for f in ci.fields {
		em_ln("rt_val f_", intern_get(f.name), ";")
	}
	for f in ci.fields {
		if f.flag {
			em_ln("uint8_t has_", intern_get(f.name), ";")
		}
	}
	em_ind = 0
	em_ln("};")
	if len(ci.fields) > 0 {
		em_ln("static rt_field cls_", cls, "_fields[] = {")
		em_ind = 1
		for f in ci.fields {
			fname := intern_get(f.name)
			present := "-1"
			if f.flag {
				present = fmt.tprintf("offsetof(%s, has_%s)", st, fname)
			}
			em_ln("RT_FIELD(", emf_c_lit(fname), ", offsetof(", st, ", f_", fname, "), ", present, "),")
		}
		em_ind = 0
		em_ln("};")
	}
	nslots := 0
	for m in ci.methods {
		if cmethods[m].needs_slot {
			nslots += 1
		}
	}
	if nslots > 0 {
		em_ln("static rt_slot cls_", cls, "_slots[] = {")
		em_ind = 1
		for m in ci.methods {
			if cmethods[m].needs_slot {
				em_ln("RT_SLOT(", emf_c_lit(intern_get(cmethods[m].name)), "),")
			}
		}
		em_ind = 0
		em_ln("};")
	}
	if len(ci.cattrs) > 0 {
		em_ln("static rt_cattr cls_", cls, "_cattrs[] = {")
		em_ind = 1
		for c in ci.cattrs {
			em_ln("RT_CATTR(", emf_c_lit(intern_get(c.name)), "),")
		}
		em_ind = 0
		em_ln("};")
	}
	fields := fmt.tprintf("cls_%s_fields", cls) if len(ci.fields) > 0 else "NULL"
	slots := fmt.tprintf("cls_%s_slots", cls) if nslots > 0 else "NULL"
	cattrs := fmt.tprintf("cls_%s_cattrs", cls) if len(ci.cattrs) > 0 else "NULL"
	bases := "NULL"
	if len(ci.bases) > 0 {
		parts := make([]string, len(ci.bases), context.temp_allocator)
		for b, k in ci.bases {
			if b.cid >= 0 {
				parts[k] = fmt.tprintf("&cls_%s_desc", emc_cls(u32(b.cid)))
			} else if b.native {
				parts[k] = fmt.tprintf("&%s", intern_get(b.name))
			} else {
				parts[k] = fmt.tprintf("&rt_exc_%s", em_exc_cname(intern_get(b.name)))
			}
		}
		em_ln("static rt_class *const cls_", cls, "_bases[] = { ", strings.join(parts, ", ", context.temp_allocator), " };")
		bases = fmt.tprintf("cls_%s_bases", cls)
	}
	em_ln("rt_class cls_", cls, "_desc = { ", emf_c_lit(display), ", ", fields, fmt.tprintf(", %d, ", len(ci.fields)), slots, // not static: nothing may call it unused when the class is never used or cast (-Wunused-variable under clang)
		fmt.tprintf(", %d, ", nslots), cattrs, fmt.tprintf(", %d, sizeof(", len(ci.cattrs)), st, "), NULL, NULL, 0, ", bases,
		fmt.tprintf(", %d, NULL, 0, 0, NULL, NULL };", len(ci.bases)))

	for m in ci.methods {
		cm := cmethods[m]
		if !cm.needs_slot {
			continue
		}
		cn := emc_cnames[m]
		em_ln("static rt_func *", cn, "__fn;")
		em_sig_decl(cn, list_get(nodes[cm.node].b))
		defaults := emf_param_defaults(cm.node)
		if defaults > 0 {
			em_ln("static rt_val ", cn, fmt.tprintf("__dflt[%d];", defaults))
			params := list_get(nodes[cm.node].b)
			npos := param_npos(params)
			first := npos - defaults
			for k in first ..< npos {
				_, def := param_split(params[3 * k + 1])
				if nodes[def].kind == .Name && nodes[def].b != 0 && symbols[nodes[def].b].kind == .Global {
					links := em_dflt_links[nodes[def].b]
					append(&links, Em_Dflt_Link{cname = cn, slot = k - first})
					em_dflt_links[nodes[def].b] = links
				}
			}
		}
	}
}

emc_prototypes :: proc() {
	for ci in classes {
		for m in ci.methods {
			if cmethods[m].live {
				em_ln(em_signature(cmethods[m].node, emc_cnames[m]), ";")
			}
		}
	}
	free_all(context.temp_allocator)
}

emc_bodies :: proc() {
	for ci in classes {
		for m in ci.methods {
			if cmethods[m].live {
				em_progress_done += 1
				if progress_stage_due() {
					progress_stage_update("%d/%d functions", em_progress_done, em_progress_total)
				}
				em_function(cmethods[m].node, emc_cnames[m])
				free_all(context.temp_allocator)
			}
		}
	}
}

// `static rt_val <method>__thunk(rt_val *args, int64_t nargs)`: the dynamic calling convention of a method (args[0] is the
// receiver). The runtime has checked the argument count and filled in the defaults.
emc_thunks :: proc() {
	for ci in classes {
		for m in ci.methods {
			if !cmethods[m].needs_slot {
				continue
			}
			em_emit_one_meth_thunk(m)
			free_all(context.temp_allocator)
		}
	}
}

emc_class_stmt :: proc(n: Node) {
	ci := classes[n.c]
	cls := emc_cls(n.c)
	if ci.dyn {
		em_ln("rt_class_init(&cls_", cls, "_desc);")
	}
	slot_methods := make([dynamic]u32, 0, len(ci.methods), context.temp_allocator)
	for m in ci.methods {
		if cmethods[m].needs_slot {
			append(&slot_methods, m)
		}
	}
	if len(slot_methods) == 0 {
		return
	}
	em_ln("{")
	em_ind += 1
	for m in slot_methods {
		cm := cmethods[m]
		cn := emc_cnames[m]
		params := list_get(nodes[cm.node].b)
		count := param_npos(params)
		defaults := emf_param_defaults(cm.node)
		for p in count - defaults ..< count {
			_, def := param_split(params[3 * p + 1])
			if nodes[def].kind == .Name && nodes[def].b != 0 && nodes[def].b in em_dflt_links {
				continue
			}
			v := em_lower(def)
			em_ln(cn, fmt.tprintf("__dflt[%d] = ", p - (count - defaults)), em_box(v, nodes[def].type), ";")
		}
	}
	em_ln(fmt.tprintf("static const rt_func_desc mdescs[%d] = {{", len(slot_methods)))
	em_ind += 1
	for m in slot_methods {
		cm := cmethods[m]
		cn := emc_cnames[m]
		params := list_get(nodes[cm.node].b)
		count := param_npos(params)
		defaults := emf_param_defaults(cm.node)
		dflt := fmt.tprintf("%s__dflt", cn) if defaults > 0 else "NULL"
		pnames := em_pack_pnames(params)
		sig := fmt.tprintf("&%s__sig", cn) if em_sig_needed(params) else "NULL"
		cf := em_func_co_flags(nodes[cm.node].flags)
		ck := em_direct_call_kind(cm.node, types[symbols[cm.sym].type])
		target := cn if ck != 0 else fmt.tprintf("%s__thunk", cn)
		em_ln(fmt.tprintf("{{ &%s__fn, (rt_fn_ptr)%s, %s, %s, %s, %s, %d, %d, %d, %d }},",
			cn, target, emf_c_lit(display_qual(cm.name, cls)), pnames, sig, dflt, count, defaults, cf, ck))
	}
	em_ind -= 1
	em_ln("};")
	mowner := split_tag_owner(emc_cnames[slot_methods[0]])
	em_mod_roots_owners[mowner] = {}
	em_ln(fmt.tprintf("rt_class_define_descs(&cls_%s_desc, mdescs, %d, &canopy_m%d_roots);", cls, len(slot_methods), ld_tag(mowner)))
	em_ind -= 1
	em_ln("}")
}

// ---- calls: constructor and direct method calls ----


emc_construct :: proc(n: Node) -> string {
	ci := classes[n.e]
	cls := emc_cls(n.e)
	st := fmt.tprintf("struct cls_%s", cls)
	if .Bad_Arity in n.flags {
		em_call_fail(n, nil)
		return fmt.tprintf("((%s *)NULL)", st)
	}
	call_args: []string
	if ci.init != 0 {
		call_args = em_bound_atoms(n, list_get(types[symbols[cmethods[ci.init].sym].type].b))[1:]
	}
	obj := em_temp_c(fmt.tprintf("%s *", st), fmt.tprintf("(%s *)rt_obj_new(&cls_%s_desc, sizeof(%s))", st, cls, st))
	if ci.init != 0 {
		all := make([]string, len(call_args) + 1, context.temp_allocator)
		all[0] = obj
		copy(all[1:], call_args)
		// CPython 3.13 and later runs an __init__ called with positional arguments behind a shim frame: a constructor
		// call uses two of the 1000 frames, so deep recursion through constructors stops at the same depth.
		em_ln("rt_enter();")
		em_ln(emc_cnames[ci.init], "(", strings.join(all, ", ", context.temp_allocator), ");")
		em_ln("rt_leave();")
	}
	return obj
}

emc_method_direct :: proc(n: Node) -> string {
	callee := nodes[n.a]
	recv := em_lower(callee.a)
	cm := cmethods[n.e]
	ft := types[symbols[cm.sym].type]
	if .Bad_Arity in n.flags {
		em_call_fail(n, []string{recv})
		return emc_dummy(n.type)
	}
	atoms := em_bound_atoms(n, list_get(ft.b))
	atoms[0] = recv
	call := fmt.tprintf("%s(%s)", emc_cnames[n.e], strings.join(atoms, ", ", context.temp_allocator))
	if types[ft.a].kind == .None {
		em_ln(call, ";")
		return "RT_NONE"
	}
	r := em_temp(ft.a, call)
	return em_coerce_atom(r, ft.a, n.type, n.pos)
}

// ---- attributes ----

// The rt_name of an interned attribute name.
emc_name :: proc(id: u32) -> string {
	idx, ok := em_cached_names[id]
	if !ok {
		idx = len(em_cached_order)
		em_cached_names[id] = idx
		append(&em_cached_order, id)
	}
	if em_par_mode {
		em_par_has_patch = true
		return em_fmt_int("canopy_nm[\x01N", idx, "\x02]")
	}
	return em_fmt_int("canopy_nm[", idx, "]")
}

em_alloc_aic :: proc() -> string {
	idx := em_aic_count
	em_aic_count += 1
	if em_par_mode {
		em_par_has_patch = true
		return em_fmt_int("&canopy_aic[\x01A", idx, "\x02]")
	}
	return em_fmt_int("&canopy_aic[", idx, "]")
}

em_alloc_sic :: proc() -> string {
	idx := em_sic_count
	em_sic_count += 1
	if em_par_mode {
		em_par_has_patch = true
		return em_fmt_int("&canopy_sic[\x01I", idx, "\x02]")
	}
	return em_fmt_int("&canopy_sic[", idx, "]")
}

em_alloc_cic :: proc() -> string {
	idx := em_cic_count
	em_cic_count += 1
	if em_par_mode {
		em_par_has_patch = true
		return em_fmt_int("&canopy_cic[\x01C", idx, "\x02]")
	}
	return em_fmt_int("&canopy_cic[", idx, "]")
}

em_sbox_lit :: proc(lit: string) -> string {
	idx, ok := em_sbox_map[lit]
	if !ok {
		alloc := context.allocator if em_par_mode else vmem.arena_allocator(&c_arena)
		owned := strings.clone(lit, alloc)
		idx = len(em_sbox_order)
		em_sbox_map[owned] = idx
		append(&em_sbox_order, owned)
	}
	if em_par_mode {
		em_par_has_patch = true
		return em_fmt_int("rt_val_str_box(&canopy_sbox[\x01S", idx, "\x02])")
	}
	return em_fmt_int("rt_val_str_box(&canopy_sbox[", idx, "])")
}

em_sbox_idx_token :: proc(lit: string) -> string {
	idx, ok := em_sbox_map[lit]
	if !ok {
		alloc := context.allocator if em_par_mode else vmem.arena_allocator(&c_arena)
		owned := strings.clone(lit, alloc)
		idx = len(em_sbox_order)
		em_sbox_map[owned] = idx
		append(&em_sbox_order, owned)
	}
	if em_par_mode {
		em_par_has_patch = true
		return em_fmt_int("\x01S", idx, "\x02")
	}
	return em_fmt_int("", idx, "")
}

// If every AST node in `items` is a single-chunk string literal, register them in canopy_sbox
// and return their index tokens for a static const uint32_t table.
em_try_sbox_indices :: proc(items: []u32) -> ([]string, bool) {
	lits := make([]string, len(items), context.temp_allocator)
	for item, k in items {
		nd := nodes[item]
		if nd.kind != .Str_Lit || types[nd.type].kind != .Str {
			return nil, false
		}
		v := em_str_lit(nd.a)
		if !strings.has_prefix(v, "RT_STR(\"") || !strings.has_suffix(v, "\")") {
			return nil, false
		}
		lit := v[7:len(v) - 1]
		if strings.contains(lit, "RT_STR(") {
			return nil, false
		}
		lits[k] = lit
	}
	out := make([]string, len(items), context.temp_allocator)
	for lit, k in lits {
		out[k] = em_sbox_idx_token(lit)
	}
	return out, true
}

// Emit `static const uint32_t tN[K] = { ... };` and return its name.
em_u32_table :: proc(vals: []string) -> string {
	em_tmp += 1
	name := em_fmt_int("t", em_tmp)
	em_ln(fmt.tprintf("static const uint32_t %s[%d] = {{", name, len(vals)))
	em_ind += 1
	for i := 0; i < len(vals); i += 16 {
		em_write_indent()
		end := min(i + 16, len(vals))
		for k in i ..< end {
			if k > i {
				strings.write_byte(&em_out, ' ')
			}
			strings.write_string(&em_out, vals[k])
			if k < len(vals) - 1 {
				strings.write_byte(&em_out, ',')
			}
		}
		strings.write_byte(&em_out, '\n')
	}
	em_ind -= 1
	em_ln("};")
	return name
}

emc_read_field :: proc(obj: string, cid: u32, f: Class_Field) -> string {
	cls := emc_cls(cid)
	fname := intern_get(f.name)
	if f.flag {
		// an absent instance field falls back to a class attribute of the same name
		for ca, ci in classes[cid].cattrs {
			if ca.name == f.name {
				cn := fmt.tprintf("cls_%s_cattrs[%d]", cls, ci)
				em_ln("if (!", obj, "->has_", fname, " && !", cn, ".present) {")
				em_ind += 1
				em_ln("rt_attr_fail_obj(&cls_", cls, "_desc, ", emf_c_lit(fname), ");")
				em_ind -= 1
				em_ln("}")
				return em_temp(TY_VALUE, fmt.tprintf("(%s->has_%s ? %s->f_%s : %s.value)", obj, fname, obj, fname, cn))
			}
		}
		em_ln("if (!", obj, "->has_", fname, ") {")
		em_ind += 1
		em_ln("rt_attr_fail_obj(&cls_", cls, "_desc, ", emf_c_lit(fname), ");")
		em_ind -= 1
		em_ln("}")
	}
	return em_temp(TY_VALUE, fmt.tprintf("%s->f_%s", obj, fname))
}

emc_write_field :: proc(obj: string, f: Class_Field, boxed: string) {
	fname := intern_get(f.name)
	em_ln(obj, "->f_", fname, " = ", boxed, ";")
	if f.flag {
		em_ln(obj, "->has_", fname, " = 1;")
	}
	em_ln("rt_gc_wb_val(&", obj, "->f_", fname, ", ", obj, "->f_", fname, ");")
}

// `del o.f`: AttributeError when the field is absent, else clear its present flag.
emc_del_field :: proc(obj: string, cid: u32, f: Class_Field, pos: u32) {
	if !f.flag {
		em_internal(pos, "del of a field without a present flag")
	}
	fname := intern_get(f.name)
	em_ln("if (!", obj, "->has_", fname, ") {")
	em_ind += 1
	em_ln("rt_attr_fail_obj(&cls_", emc_cls(cid), "_desc, ", emf_c_lit(fname), ");")
	em_ind -= 1
	em_ln("}")
	em_ln(obj, "->f_", fname, " = rt_val_none();")
	em_ln(obj, "->has_", fname, " = 0;")
}

emc_read_cattr :: proc(cid: u32, index: u32) -> string {
	cls := emc_cls(cid)
	cn := fmt.tprintf("cls_%s_cattrs[%d]", cls, index)
	em_ln("if (!", cn, ".present) {")
	em_ind += 1
	em_ln("rt_attr_fail_class(&cls_", cls, "_desc, ", emf_c_lit(intern_get(classes[cid].cattrs[index].name)), ");")
	em_ind -= 1
	em_ln("}")
	return em_temp(TY_VALUE, fmt.tprintf("%s.value", cn))
}

// Does the attribute node's object need to be evaluated (a class name is not a value)?
emc_has_object :: proc(tn: Node) -> bool {
	return tn.d == ATTR_FIELD || tn.d == ATTR_DYNAMIC
}

// A call with keyword arguments (Call.c) through the runtime: fn is the callee value (a function, a bound method or a class). The arguments
// are evaluated left to right, positional ones first.
emc_call_kw :: proc(n: Node, fn: string) -> string {
	args := list_get(n.b)
	kws := list_get(n.c)
	nk := len(kws) / 2
	items := make([]u32, len(args) + nk, context.temp_allocator)
	copy(items, args)
	names := make([]string, nk, context.temp_allocator)
	for k in 0 ..< nk {
		names[k] = emf_c_lit(intern_get(kws[2 * k]))
		items[len(args) + k] = kws[2 * k + 1]
	}
	atoms := em_elements(items)
	pos := "NULL"
	if len(args) > 0 {
		pos = em_array(atoms[:len(args)])
	}
	kv := em_array(atoms[len(args):])
	nm := "NULL"
	if nk > 0 {
		nm = fmt.tprintf("(const char *const[]){{ %s }}", strings.join(names, ", ", context.temp_allocator))
	}
	return em_temp(TY_VALUE, fmt.tprintf("rt_call_kw(%s, %s, %d, %s, %s, %d)", fn, pos, len(args), nm, kv, nk))
}

// `C(args)` of a hierarchy class: the runtime allocates the instance and runs the first __init__ along the MRO.
emc_construct_dyn :: proc(n: Node) -> string {
	args := list_get(n.b)
	cv := fmt.tprintf("rt_val_class(&cls_%s_desc)", emc_cls(n.e))
	if n.c != 0 {
		return emc_call_kw(n, cv)
	}
	if len(args) == 0 {
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_call(%s, NULL, 0)", cv))
	}
	arr := em_array(em_elements(args))
	return em_temp(TY_VALUE, fmt.tprintf("rt_val_call(%s, %s, %d)", cv, arr, len(args)))
}

// `super().m(args)`: look m up on the receiver's MRO after the class of the super() call and call it with the receiver.
emc_super_call :: proc(n: Node) -> string {
	callee := nodes[n.a]
	sup := nodes[callee.a]
	self := em_lower(sup.b)
	self = em_box(self, nodes[sup.b].type)
	if sup.c == 0 {
		cls := em_box(em_lower(sup.a), nodes[sup.a].type)
		if n.c != 0 {
			return emc_call_kw(n, fmt.tprintf("rt_super_attr_v(%s, %s, %s)", cls, self, emc_name(callee.b)))
		}
		rargs := list_get(n.b)
		rarr := "NULL"
		if len(rargs) > 0 {
			rarr = em_array(em_elements(rargs))
		}
		return em_temp(TY_VALUE, fmt.tprintf("rt_super_call_v(%s, %s, %s, %s, %d)", cls, self, emc_name(callee.b), rarr, len(rargs)))
	}
	if n.c != 0 {
		return emc_call_kw(n, fmt.tprintf("rt_super_attr(&cls_%s_desc, %s, %s)", emc_cls(n.e), self, emc_name(callee.b)))
	}
	args := list_get(n.b)
	arr := "NULL"
	if len(args) > 0 {
		arr = em_array(em_elements(args))
	}
	return em_temp(TY_VALUE, fmt.tprintf("rt_super_call(&cls_%s_desc, %s, %s, %s, %d)", emc_cls(n.e), self, emc_name(callee.b), arr, len(args)))
}

// Load of attribute node tn whose object (when it has one) is already evaluated to the atom obj.
emc_attr_load_from :: proc(tn: Node, obj: string) -> string {
	switch tn.d {
	case ATTR_FIELD:
		cid := types[nodes[tn.a].type].a
		return emc_read_field(obj, cid, classes[cid].fields[tn.e])
	case ATTR_DYNAMIC:
		ot := nodes[tn.a].type
		if tn.type == TY_FLOAT && ot == TY_COMPLEX {
			fn := "rt_complex_real" if intern_get(tn.b) == "real" else "rt_complex_imag"
			return em_temp(TY_FLOAT, fmt.tprintf("%s(%s)", fn, obj))
		}
		v := em_temp(TY_VALUE, fmt.tprintf("rt_val_getattr_ic(%s, %s, %s)", em_box(obj, ot), emc_name(tn.b), em_alloc_aic()))
		if tn.type != TY_VALUE && tn.type != TY_INVALID && types[tn.type].kind != .Value {
			return em_coerce_atom(v, TY_VALUE, tn.type, tn.pos)
		}
		return v
	case ATTR_CLASS_ATTR:
		return emc_read_cattr(tn.c, tn.e)
	case ATTR_SUPER:
		self := em_lower(nodes[tn.a].b)
		if nodes[tn.a].c == 0 {
			rcls := em_box(em_lower(nodes[tn.a].a), nodes[nodes[tn.a].a].type)
			return em_temp(TY_VALUE, fmt.tprintf("rt_super_attr_v(%s, %s, %s)", rcls, em_box(self, nodes[nodes[tn.a].b].type), emc_name(tn.b)))
		}
		return em_temp(TY_VALUE, fmt.tprintf("rt_super_attr(&cls_%s_desc, %s, %s)", emc_cls(tn.c), em_box(self, nodes[nodes[tn.a].b].type), emc_name(tn.b)))
	case ATTR_NATIVE:
		mod_name := intern_get(tn.c)
		em_use_native_mod(mod_name)
		return em_temp(TY_VALUE, fmt.tprintf("rt_native_attr(%s, %s)", emf_c_lit(mod_name), emf_c_lit(intern_get(tn.b))))
	}
	em_internal(tn.pos, "an attribute access the emitter does not know")
}

// `o.name` as a value.
emc_attr_load :: proc(n: Node) -> string {
	obj := ""
	if emc_has_object(n) {
		obj = em_lower(n.a)
	}
	return emc_attr_load_from(n, obj)
}

// Store of the atom v (static type vt, boxed here) into attribute node tn whose object is the atom obj.
emc_attr_store_to :: proc(tn: Node, obj: string, v: string, vt: Type_Id) {
	bv := em_box(v, vt)
	switch tn.d {
	case ATTR_FIELD:
		cid := types[nodes[tn.a].type].a
		emc_write_field(obj, classes[cid].fields[tn.e], bv)
	case ATTR_DYNAMIC:
		em_ln("rt_val_setattr_ic(", em_box(obj, nodes[tn.a].type), ", ", emc_name(tn.b), ", ", bv, ", ", em_alloc_sic(), ");")
	case ATTR_CLASS_ATTR:
		cn := fmt.tprintf("cls_%s_cattrs[%d]", emc_cls(tn.c), tn.e)
		em_ln(cn, ".value = ", bv, ";")
		em_ln(cn, ".present = 1;")
		em_ln("rt_gc_class_wb(&cls_", emc_cls(tn.c), "_desc);")
		em_ln("rt_mro_cache_invalidate();")
	case ATTR_NATIVE:
		mod_name := intern_get(tn.c)
		em_use_native_mod(mod_name)
		em_ln("rt_val_setattr(rt_native_module(", emf_c_lit(mod_name), "), ", emc_name(tn.b), ", ", bv, ");")
	case ATTR_CLASS_SLOT:
		slot := -1
		slot_idx := 0
		for m in classes[tn.c].methods {
			if !cmethods[m].needs_slot {
				continue
			}
			if m == tn.e {
				slot = slot_idx
				break
			}
			slot_idx += 1
		}
		if slot < 0 {
			em_internal(tn.pos, "a method slot that the class does not have")
		}
		cn := fmt.tprintf("cls_%s_slots[%d]", emc_cls(tn.c), slot)
		em_ln(cn, ".fn = ", bv, ";")
		em_ln(cn, ".set = 1;")
		em_ln("rt_gc_class_wb(&cls_", emc_cls(tn.c), "_desc);")
		em_ln("rt_mro_cache_invalidate();")
	case:
		em_internal(tn.pos, "an attribute store the emitter does not know")
	}
}

// The assignment `o.name = v` (the value was evaluated first; the object is evaluated now).
emc_attr_store :: proc(target: u32, v: string, vt: Type_Id) {
	tn := nodes[target]
	obj := ""
	if emc_has_object(tn) {
		obj = em_lower(tn.a)
	}
	emc_attr_store_to(tn, obj, v, vt)
}

// `o.name op= v`: the object is evaluated once, loaded, updated and stored back.
emc_attr_aug :: proc(n: Node) {
	tn := nodes[n.a]
	obj := ""
	if emc_has_object(tn) {
		obj = em_lower(tn.a)
		if strings.has_prefix(obj, "py_") {
			obj = em_temp(nodes[tn.a].type, obj)
		}
	}
	cur := emc_attr_load_from(tn, obj)
	v := em_lower(n.b)
	em_aug_update(n, cur, TY_VALUE, v, nodes[n.b].type)
	emc_attr_store_to(tn, obj, cur, TY_VALUE)
}

// `del o.name`
emc_attr_del :: proc(tn: Node) {
	switch tn.d {
	case ATTR_FIELD:
		obj := em_lower(tn.a)
		cid := types[nodes[tn.a].type].a
		emc_del_field(obj, cid, classes[cid].fields[tn.e], tn.pos)
		return
	case ATTR_DYNAMIC:
		obj := em_lower(tn.a)
		em_ln("rt_val_delattr(", em_box(obj, nodes[tn.a].type), ", ", emc_name(tn.b), ");")
		return
	case ATTR_NATIVE:
		mod_name := intern_get(tn.c)
		em_use_native_mod(mod_name)
		em_ln("rt_val_delattr(rt_native_module(", emf_c_lit(mod_name), "), ", emc_name(tn.b), ");")
		return
	}
	em_internal(tn.pos, "a del of an attribute the emitter does not know")
}

// hasattr / getattr / setattr / delattr. A constant name (Call.d is ATTR_FIELD or ATTR_DYNAMIC) compiles like `o.name`
// and friends; a computed name (ATTR_COMPUTED) goes through the runtime's name tables.
emc_attr_builtin :: proc(n: Node) -> string {
	args := list_get(n.b)
	o := em_lower(args[0])
	ot := nodes[args[0]].type
	name: string
	if n.d != ATTR_COMPUTED {
		name = emc_name(nodes[args[1]].a)
	} else {
		nm := em_lower(args[1])
		name = fmt.tprintf("rt_name_of_val(%s)", em_box(nm, nodes[args[1]].type))
	}
	field := n.d == ATTR_FIELD
	cid: u32
	f: Class_Field
	if field {
		cid = types[ot].a
		f = classes[cid].fields[n.e]
	}
	#partial switch n.builtin {
	case .Hasattr:
		if field {
			if !f.flag {
				emf_discard(o)
				return "true"
			}
			return em_temp(TY_BOOL, fmt.tprintf("%s->has_%s", o, intern_get(f.name)))
		}
		return em_temp(TY_BOOL, fmt.tprintf("rt_val_hasattr(%s, %s)", em_box(o, ot), name))
	case .Getattr:
		if len(args) == 3 {
			dv := em_lower(args[2])
			dt := nodes[args[2]].type
			if field {
				if f.flag {
					res := em_temp(TY_VALUE, em_box(dv, dt))
					em_ln("if (", o, "->has_", intern_get(f.name), ") {")
					em_ind += 1
					em_ln(res, " = ", o, "->f_", intern_get(f.name), ";")
					em_ind -= 1
					em_ln("}")
					return res
				}
				emf_discard(dv)
				return emc_read_field(o, cid, f)
			}
			return em_temp(TY_VALUE, fmt.tprintf("rt_val_getattr_default(%s, %s, %s)", em_box(o, ot), name, em_box(dv, dt)))
		}
		if field {
			return emc_read_field(o, cid, f)
		}
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_getattr(%s, %s)", em_box(o, ot), name))
	case .Setattr:
		v := em_lower(args[2])
		vt := nodes[args[2]].type
		if field {
			emc_write_field(o, f, em_box(v, vt))
		} else {
			em_ln("rt_val_setattr(", em_box(o, ot), ", ", name, ", ", em_box(v, vt), ");")
		}
		return "RT_NONE"
	case .Delattr:
		if field {
			emc_del_field(o, cid, f, n.pos)
		} else {
			em_ln("rt_val_delattr(", em_box(o, ot), ", ", name, ");")
		}
		return "RT_NONE"
	}
	em_internal(n.pos, "an attribute builtin the emitter does not know")
}

// isinstance(x, T) with user classes in T: `rt_val_isinstance_class` for every class name of T, joined with `||`.
emc_isinstance_classes :: proc(t: u32, xv: string, sb: ^strings.Builder) {
	nd := nodes[t]
	if nd.kind == .Binary && nd.op == .Bit_Or {
		emc_isinstance_classes(nd.a, xv, sb)
		emc_isinstance_classes(nd.b, xv, sb)
		return
	}
	members := []u32{t}
	if nd.kind == .Tuple_Display {
		members = list_get(nd.a)
	}
	for m in members {
		if nodes[m].c == 0 {
			if nodes[m].kind == .Name && nodes[m].b != 0 && symbols[nodes[m].b].kind == .Builtin && symbols[nodes[m].b].builtin == .Exc_Class {
				if strings.builder_len(sb^) > 0 {
					strings.write_string(sb, " || ")
				}
				strings.write_string(sb, fmt.tprintf("rt_val_isinstance_class(%s, &rt_exc_%s)", xv, em_exc_cname(intern_get(nodes[m].a))))
			}
			continue
		}
		if strings.builder_len(sb^) > 0 {
			strings.write_string(sb, " || ")
		}
		strings.write_string(sb, fmt.tprintf("rt_val_isinstance_class(%s, &cls_%s_desc)", xv, emc_cls(nodes[m].c - 1)))
	}
}

// The message is evaluated only when the test fails.
em_assert :: proc(n: Node) {
	c := em_cond(n.a)
	em_ln("if (", em_negate(c), ") {")
	em_ind += 1
	if n.b == 0 {
		em_ln("rt_assert_fail();")
	} else {
		m := em_lower(n.b)
		s := em_to_str(m, nodes[n.b].type)
		em_ln("rt_assert_fail_msg(", s, ");")
	}
	em_ind -= 1
	em_ln("}")
}
