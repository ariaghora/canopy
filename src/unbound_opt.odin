package main

import "core:strings"

// Post-check sound elision of provably redundant `rt_unbound_global` checks (and `py_<g>_set` flags).
//
// Soundness invariant ("monotonic latch"):
// A module global `g` is monotonic iff:
//   - `symbols[g].kind == .Global`
//   - `symbols[g].glob == 0` and `!ck_eval_globals` (cannot be deleted via `globals()` or `eval`/`exec`)
//   - `g` is never targeted by `del g` anywhere in the program (`!ever_del[g]`).
// Once a monotonic global becomes bound, it remains bound for the rest of the process lifetime.
//
// Using only monotonic globals, this pass proves `.Maybe_Unbound` redundant in four sound cases:
//   1. Top-level static globals unconditionally assigned before every module-level callsite (`ck_sites`),
//      including all `__canopy_modobj_* = None` records emitted at the top of the program.
//   2. Dynamic module init functions (`__canopy_init_m<T>`) that are neither in an import cycle nor
//      transitively reachable from a `try` block: globals unconditionally assigned during the initial
//      T-inert prefix of `__canopy_init_m<T>` (before any function/method/class of T is invoked or
//      escaped) are guaranteed bound upon entry to every function/method of module T.
//   3. When a function calls another safe (acyclic, non-try) `__canopy_init_m<U>()`, all monotonic
//      globals definitely assigned at the end of `__canopy_init_m<U>()` are bound after the call returns.
//   4. Intra-function definite-assignment and dominating-checked-read propagation (strictly respecting
//      `if/else`, `try/except`, `while/for`, and short-circuiting expressions): once a monotonic global
//      is unconditionally assigned or checked on every path reaching a read, later dominated reads need
//      no `rt_unbound_global` check.

Uo_Ctx :: struct {
	nwords:        int,
	mono:          []u64,
	def_slot_sym:  map[u32]u32,
	init_sym_tag:  map[u32]int,
	init_safe:     map[int]bool,
	init_end_must: map[int][]u64,
	elide:         bool,
}

uo_set :: #force_inline proc(b: []u64, s: u32) {
	b[s >> 6] |= u64(1) << (s & 63)
}

uo_clear :: #force_inline proc(b: []u64, s: u32) {
	b[s >> 6] &~= u64(1) << (s & 63)
}

uo_has :: #force_inline proc(b: []u64, s: u32) -> bool {
	w := int(s >> 6)
	return w < len(b) && (b[w] & (u64(1) << (s & 63))) != 0
}

uo_or :: proc(dst, src: []u64) {
	for i in 0 ..< len(dst) {
		dst[i] |= src[i]
	}
}

uo_and :: proc(dst, src: []u64) {
	for i in 0 ..< len(dst) {
		dst[i] &= src[i]
	}
}

uo_clone :: proc(src: []u64) -> []u64 {
	out := make([]u64, len(src), context.temp_allocator)
	copy(out, src)
	return out
}

uo_parse_init_tag :: proc(name: string) -> (int, bool) {
	prefix :: "__canopy_init_m"
	if !strings.has_prefix(name, prefix) {
		return 0, false
	}
	rest := name[len(prefix):]
	if len(rest) == 0 {
		return 0, false
	}
	val := 0
	for i in 0 ..< len(rest) {
		c := rest[i]
		if c < '0' || c > '9' {
			return 0, false
		}
		val = val * 10 + int(c - '0')
	}
	return val, true
}

uo_parse_mod_tag :: proc(name: string) -> (int, bool) {
	prefix :: "__canopy_m"
	if !strings.has_prefix(name, prefix) {
		return 0, false
	}
	rest := name[len(prefix):]
	val := 0
	i := 0
	for i < len(rest) && rest[i] >= '0' && rest[i] <= '9' {
		val = val * 10 + int(rest[i] - '0')
		i += 1
	}
	if i == 0 || i >= len(rest) || rest[i] != '_' {
		return 0, false
	}
	return val, true
}

uo_mark_target :: proc(ctx: ^Uo_Ctx, target: u32, must: []u64) {
	if target == 0 {
		return
	}
	nd := nodes[target]
	#partial switch nd.kind {
	case .Name:
		if nd.b != 0 && uo_has(ctx.mono, nd.b) {
			uo_set(must, nd.b)
		}
	case .Tuple_Display, .List_Display:
		for item in list_get(nd.a) {
			uo_mark_target(ctx, item, must)
		}
	case .Starred:
		uo_mark_target(ctx, nd.a, must)
	case .Subscript:
		uo_walk_expr(ctx, nd.a, must)
		uo_walk_expr(ctx, nd.b, must)
	case .Attribute:
		uo_walk_expr(ctx, nd.a, must)
	}
}

uo_walk_expr :: proc(ctx: ^Uo_Ctx, id: u32, must: []u64) {
	if id == 0 {
		return
	}
	nd := nodes[id]
	#partial switch nd.kind {
	case .Name:
		if nd.b != 0 && uo_has(ctx.mono, nd.b) {
			if .Maybe_Unbound in nd.flags {
				if uo_has(must, nd.b) {
					if ctx.elide {
						nodes[id].flags -= {.Maybe_Unbound}
					}
				} else {
					uo_set(must, nd.b)
				}
			} else {
				uo_set(must, nd.b)
			}
		}
	case .Unary, .Starred, .Attribute:
		uo_walk_expr(ctx, nd.a, must)
	case .Binary, .Subscript:
		uo_walk_expr(ctx, nd.a, must)
		uo_walk_expr(ctx, nd.b, must)
	case .Slice:
		uo_walk_expr(ctx, nd.a, must)
		uo_walk_expr(ctx, nd.b, must)
		uo_walk_expr(ctx, nd.c, must)
	case .Bool_Op:
		uo_walk_expr(ctx, nd.a, must)
		rhs_m := uo_clone(must)
		uo_walk_expr(ctx, nd.b, rhs_m)
	case .Compare:
		uo_walk_expr(ctx, nd.a, must)
		pairs := list_get(nd.b)
		if len(pairs) >= 2 {
			uo_walk_expr(ctx, pairs[1], must)
		}
		if len(pairs) >= 4 {
			cm := uo_clone(must)
			for k := 2; k < len(pairs); k += 2 {
				uo_walk_expr(ctx, pairs[k + 1], cm)
			}
		}
	case .If_Exp:
		uo_walk_expr(ctx, nd.a, must)
		tm := uo_clone(must)
		em := uo_clone(must)
		uo_walk_expr(ctx, nd.b, tm)
		uo_walk_expr(ctx, nd.c, em)
		copy(must, tm)
		uo_and(must, em)
	case .Call:
		if nd.builtin == .Mod_Set {
			args := list_get(nd.b)
			if len(args) >= 1 {
				uo_walk_expr(ctx, args[0], must)
			}
			return
		}
		uo_walk_expr(ctx, nd.a, must)
		for a in list_get(nd.b) {
			uo_walk_expr(ctx, a, must)
		}
		kws := list_get(nd.c)
		for k := 0; k + 1 < len(kws); k += 2 {
			uo_walk_expr(ctx, kws[k + 1], must)
		}
		if nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 {
			if utag, ok := ctx.init_sym_tag[nodes[nd.a].b]; ok && ctx.init_safe[utag] {
				if em, has := ctx.init_end_must[utag]; has {
					uo_or(must, em)
				}
			}
		}
	case .List_Display, .Tuple_Display, .Set_Display:
		for item in list_get(nd.a) {
			uo_walk_expr(ctx, item, must)
		}
	case .Dict_Display:
		words := list_get(nd.a)
		for k := 0; k + 1 < len(words); k += 2 {
			if !is_dict_unpack_key(words[k]) {
				uo_walk_expr(ctx, words[k], must)
			}
			uo_walk_expr(ctx, words[k + 1], must)
		}
	case .Walrus:
		uo_walk_expr(ctx, nd.b, must)
		uo_mark_target(ctx, nd.a, must)
	case .List_Comp, .Gen_Exp:
		clauses := list_get(nd.b)
		cm := uo_clone(must)
		for cl, ci in clauses {
			cnd := nodes[cl]
			if ci == 0 {
				uo_walk_expr(ctx, cnd.b, must)
				copy(cm, must)
			} else {
				uo_walk_expr(ctx, cnd.b, cm)
			}
			uo_mark_target(ctx, cnd.a, cm)
			for flt in list_get(cnd.c) {
				uo_walk_expr(ctx, flt, cm)
			}
		}
		uo_walk_expr(ctx, nd.a, cm)
	}
}

// Returns true when control definitely exits (return/raise/break/continue) before falling through.
uo_walk_stmt :: proc(ctx: ^Uo_Ctx, s: u32, must: []u64) -> bool {
	nd := nodes[s]
	#partial switch nd.kind {
	case .Pass, .Import, .Import_From:
		return false
	case .Break, .Continue:
		return true
	case .Return:
		uo_walk_expr(ctx, nd.a, must)
		return true
	case .Raise:
		uo_walk_expr(ctx, nd.a, must)
		uo_walk_expr(ctx, nd.b, must)
		return true
	case .Expr_Stmt:
		uo_walk_expr(ctx, nd.a, must)
		return false
	case .Assign:
		uo_walk_expr(ctx, nd.b, must)
		uo_mark_target(ctx, nd.a, must)
		if nd.c != 0 {
			for t in list_get(nd.c) {
				uo_mark_target(ctx, t, must)
			}
		}
		return false
	case .Ann_Assign:
		if nd.c != 0 {
			uo_walk_expr(ctx, nd.c, must)
			uo_mark_target(ctx, nd.a, must)
		}
		return false
	case .Aug_Assign:
		uo_walk_expr(ctx, nd.a, must)
		uo_walk_expr(ctx, nd.b, must)
		uo_mark_target(ctx, nd.a, must)
		return false
	case .Assert:
		uo_walk_expr(ctx, nd.a, must)
		if nd.b != 0 {
			am := uo_clone(must)
			uo_walk_expr(ctx, nd.b, am)
		}
		return false
	case .Del:
		for t in list_get(nd.a) {
			tn := nodes[t]
			if tn.kind == .Subscript {
				uo_walk_expr(ctx, tn.a, must)
				uo_walk_expr(ctx, tn.b, must)
			} else if tn.kind == .Attribute {
				uo_walk_expr(ctx, tn.a, must)
			}
		}
		return false
	case .If:
		uo_walk_expr(ctx, nd.a, must)
		tm := uo_clone(must)
		em := uo_clone(must)
		tdead := uo_walk_stmts(ctx, list_get(nd.b), tm)
		edead := uo_walk_stmts(ctx, list_get(nd.c), em)
		if !tdead && !edead {
			copy(must, tm)
			uo_and(must, em)
			return false
		} else if !tdead {
			copy(must, tm)
			return false
		} else if !edead {
			copy(must, em)
			return false
		}
		return true
	case .While:
		uo_walk_expr(ctx, nd.a, must)
		bm := uo_clone(must)
		_ = uo_walk_stmts(ctx, list_get(nd.b), bm)
		if nd.c != 0 {
			em := uo_clone(must)
			_ = uo_walk_stmts(ctx, list_get(nd.c), em)
		}
		return false
	case .For:
		uo_walk_expr(ctx, nd.b, must)
		bm := uo_clone(must)
		uo_mark_target(ctx, nd.a, bm)
		_ = uo_walk_stmts(ctx, list_get(nd.c), bm)
		if nd.d != 0 {
			em := uo_clone(must)
			_ = uo_walk_stmts(ctx, list_get(nd.d), em)
		}
		return false
	case .Try:
		pre := uo_clone(must)
		tm := uo_clone(pre)
		tdead := uo_walk_stmts(ctx, list_get(nd.a), tm)
		if !tdead && nd.c != 0 {
			tdead = uo_walk_stmts(ctx, list_get(nd.c), tm)
		}
		joined := make([]u64, ctx.nwords, context.temp_allocator)
		joined_any := false
		if !tdead {
			copy(joined, tm)
			joined_any = true
		}
		for h in list_get(nd.b) {
			hm := uo_clone(pre)
			if nodes[h].a != 0 {
				uo_walk_expr(ctx, nodes[h].a, hm)
			}
			hdead := uo_walk_stmts(ctx, list_get(nodes[h].c), hm)
			if !hdead {
				if !joined_any {
					copy(joined, hm)
					joined_any = true
				} else {
					uo_and(joined, hm)
				}
			}
		}
		if nd.d != 0 {
			fm := uo_clone(joined) if joined_any else uo_clone(pre)
			fdead := uo_walk_stmts(ctx, list_get(nd.d), fm)
			if joined_any && !fdead {
				copy(must, fm)
				return false
			}
			return true
		}
		if joined_any {
			copy(must, joined)
			return false
		}
		return true
	case .Func_Def:
		if slot_sym, ok := ctx.def_slot_sym[s]; ok && uo_has(ctx.mono, slot_sym) {
			uo_set(must, slot_sym)
		}
		return false
	case .Class_Def:
		if int(nd.c) < len(classes) {
			csym := classes[nd.c].sym
			if csym != 0 && uo_has(ctx.mono, csym) {
				uo_set(must, csym)
			}
		}
		return false
	}
	return false
}

uo_walk_stmts :: proc(ctx: ^Uo_Ctx, stmts: []u32, must: []u64) -> bool {
	for s in stmts {
		if uo_walk_stmt(ctx, s, must) {
			return true
		}
	}
	return false
}

// Collect direct calls to `__canopy_init_m<U>()` within a statement subtree, recording edges and `in_try`.
uo_scan_init_calls :: proc(id: u32, cur_tag: int, in_try: bool, init_sym_tag: ^map[u32]int, edges: ^map[int][dynamic]int, try_tags: ^map[int]bool) {
	if id == 0 {
		return
	}
	nd := nodes[id]
	#partial switch nd.kind {
	case .Call:
		if nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 {
			if utag, ok := init_sym_tag[nodes[nd.a].b]; ok {
				if in_try {
					try_tags[utag] = true
				}
				if cur_tag >= 0 && utag != cur_tag {
					list := edges[cur_tag]
					seen := false
					for x in list {
						if x == utag {
							seen = true
							break
						}
					}
					if !seen {
						append(&list, utag)
						edges[cur_tag] = list
					}
				}
			}
		}
		uo_scan_init_calls(nd.a, cur_tag, in_try, init_sym_tag, edges, try_tags)
		for a in list_get(nd.b) {
			uo_scan_init_calls(a, cur_tag, in_try, init_sym_tag, edges, try_tags)
		}
		kws := list_get(nd.c)
		for k := 0; k + 1 < len(kws); k += 2 {
			uo_scan_init_calls(kws[k + 1], cur_tag, in_try, init_sym_tag, edges, try_tags)
		}
	case .Try:
		for s in list_get(nd.a) {
			uo_scan_init_calls(s, cur_tag, true, init_sym_tag, edges, try_tags)
		}
		for h in list_get(nd.b) {
			uo_scan_init_calls(nodes[h].a, cur_tag, in_try, init_sym_tag, edges, try_tags)
			for s in list_get(nodes[h].c) {
				uo_scan_init_calls(s, cur_tag, in_try, init_sym_tag, edges, try_tags)
			}
		}
		for s in list_get(nd.c) {
			uo_scan_init_calls(s, cur_tag, in_try, init_sym_tag, edges, try_tags)
		}
		for s in list_get(nd.d) {
			uo_scan_init_calls(s, cur_tag, in_try, init_sym_tag, edges, try_tags)
		}
	case .If:
		uo_scan_init_calls(nd.a, cur_tag, in_try, init_sym_tag, edges, try_tags)
		for s in list_get(nd.b) {
			uo_scan_init_calls(s, cur_tag, in_try, init_sym_tag, edges, try_tags)
		}
		for s in list_get(nd.c) {
			uo_scan_init_calls(s, cur_tag, in_try, init_sym_tag, edges, try_tags)
		}
	case .While:
		uo_scan_init_calls(nd.a, cur_tag, in_try, init_sym_tag, edges, try_tags)
		for s in list_get(nd.b) {
			uo_scan_init_calls(s, cur_tag, in_try, init_sym_tag, edges, try_tags)
		}
		for s in list_get(nd.c) {
			uo_scan_init_calls(s, cur_tag, in_try, init_sym_tag, edges, try_tags)
		}
	case .For:
		uo_scan_init_calls(nd.b, cur_tag, in_try, init_sym_tag, edges, try_tags)
		for s in list_get(nd.c) {
			uo_scan_init_calls(s, cur_tag, in_try, init_sym_tag, edges, try_tags)
		}
		for s in list_get(nd.d) {
			uo_scan_init_calls(s, cur_tag, in_try, init_sym_tag, edges, try_tags)
		}
	case .Expr_Stmt, .Return, .Unary, .Starred, .Attribute:
		uo_scan_init_calls(nd.a, cur_tag, in_try, init_sym_tag, edges, try_tags)
	case .Assign, .Aug_Assign, .Binary, .Bool_Op, .Subscript, .Walrus, .Raise, .Assert:
		uo_scan_init_calls(nd.a, cur_tag, in_try, init_sym_tag, edges, try_tags)
		uo_scan_init_calls(nd.b, cur_tag, in_try, init_sym_tag, edges, try_tags)
	case .Ann_Assign, .If_Exp, .Slice:
		uo_scan_init_calls(nd.a, cur_tag, in_try, init_sym_tag, edges, try_tags)
		uo_scan_init_calls(nd.b, cur_tag, in_try, init_sym_tag, edges, try_tags)
		uo_scan_init_calls(nd.c, cur_tag, in_try, init_sym_tag, edges, try_tags)
	case .Compare:
		uo_scan_init_calls(nd.a, cur_tag, in_try, init_sym_tag, edges, try_tags)
		pairs := list_get(nd.b)
		for k := 0; k + 1 < len(pairs); k += 2 {
			uo_scan_init_calls(pairs[k + 1], cur_tag, in_try, init_sym_tag, edges, try_tags)
		}
	case .List_Display, .Tuple_Display, .Set_Display:
		for item in list_get(nd.a) {
			uo_scan_init_calls(item, cur_tag, in_try, init_sym_tag, edges, try_tags)
		}
	case .Dict_Display:
		words := list_get(nd.a)
		for k := 0; k + 1 < len(words); k += 2 {
			if !is_dict_unpack_key(words[k]) {
				uo_scan_init_calls(words[k], cur_tag, in_try, init_sym_tag, edges, try_tags)
			}
			uo_scan_init_calls(words[k + 1], cur_tag, in_try, init_sym_tag, edges, try_tags)
		}
	case .List_Comp, .Gen_Exp:
		uo_scan_init_calls(nd.a, cur_tag, in_try, init_sym_tag, edges, try_tags)
		for cl in list_get(nd.b) {
			uo_scan_init_calls(nodes[cl].b, cur_tag, in_try, init_sym_tag, edges, try_tags)
			for flt in list_get(nodes[cl].c) {
				uo_scan_init_calls(flt, cur_tag, in_try, init_sym_tag, edges, try_tags)
			}
		}
	}
}

// Conservative check: returns true if subtree `id` inside `__canopy_init_m<tag>` could invoke or escape
// any function, method, or class belonging to module `tag` (or expose module `tag` via getmod).
uo_may_call_or_escape_mod :: proc(id: u32, tag: int, init_sym_tag: ^map[u32]int, init_safe: ^map[int]bool) -> bool {
	if id == 0 {
		return false
	}
	nd := nodes[id]
	#partial switch nd.kind {
	case .Pass, .Import, .Import_From, .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit:
		return false
	case .Func_Def:
		// A plain module-level def binds the function without calling or escaping it to external code.
		return false
	case .Class_Def, .Lambda, .List_Comp, .Gen_Exp:
		return true
	case .Name:
		if nd.b == 0 {
			return false
		}
		sname := intern_get(nd.a)
		if strings.has_prefix(sname, "__canopy_getmod_") {
			return true
		}
		k := symbols[nd.b].kind
		if k == .Func || k == .Class {
			if t, ok := uo_parse_mod_tag(intern_get(symbols[nd.b].name)); ok && t == tag {
				return true
			}
		}
		return false
	case .Call:
		callee := nodes[nd.a]
		if callee.kind == .Name && callee.b != 0 {
			if utag, ok := init_sym_tag[callee.b]; ok {
				if utag == tag || !init_safe[utag] {
					return true
				}
				// Calling another acyclic, non-try module init cannot reach `tag`.
				return false
			}
		}
		if uo_may_call_or_escape_mod(nd.a, tag, init_sym_tag, init_safe) {
			return true
		}
		for a in list_get(nd.b) {
			if uo_may_call_or_escape_mod(a, tag, init_sym_tag, init_safe) {
				return true
			}
		}
		kws := list_get(nd.c)
		for k := 0; k + 1 < len(kws); k += 2 {
			if uo_may_call_or_escape_mod(kws[k + 1], tag, init_sym_tag, init_safe) {
				return true
			}
		}
		return false
	case .Expr_Stmt, .Return, .Unary, .Starred, .Attribute:
		return uo_may_call_or_escape_mod(nd.a, tag, init_sym_tag, init_safe)
	case .Assign:
		// Only check RHS; plain Name LHS targets just store into a global.
		if uo_may_call_or_escape_mod(nd.b, tag, init_sym_tag, init_safe) {
			return true
		}
		if nodes[nd.a].kind != .Name && uo_may_call_or_escape_mod(nd.a, tag, init_sym_tag, init_safe) {
			return true
		}
		if nd.c != 0 {
			for t in list_get(nd.c) {
				if nodes[t].kind != .Name && uo_may_call_or_escape_mod(t, tag, init_sym_tag, init_safe) {
					return true
				}
			}
		}
		return false
	case .Ann_Assign:
		return (nd.c != 0 && uo_may_call_or_escape_mod(nd.c, tag, init_sym_tag, init_safe)) ||
			(nodes[nd.a].kind != .Name && uo_may_call_or_escape_mod(nd.a, tag, init_sym_tag, init_safe))
	case .Aug_Assign, .Binary, .Bool_Op, .Subscript, .Walrus, .Raise, .Assert:
		return uo_may_call_or_escape_mod(nd.a, tag, init_sym_tag, init_safe) ||
			uo_may_call_or_escape_mod(nd.b, tag, init_sym_tag, init_safe)
	case .If_Exp, .Slice:
		return uo_may_call_or_escape_mod(nd.a, tag, init_sym_tag, init_safe) ||
			uo_may_call_or_escape_mod(nd.b, tag, init_sym_tag, init_safe) ||
			uo_may_call_or_escape_mod(nd.c, tag, init_sym_tag, init_safe)
	case .Compare:
		if uo_may_call_or_escape_mod(nd.a, tag, init_sym_tag, init_safe) {
			return true
		}
		pairs := list_get(nd.b)
		for k := 0; k + 1 < len(pairs); k += 2 {
			if uo_may_call_or_escape_mod(pairs[k + 1], tag, init_sym_tag, init_safe) {
				return true
			}
		}
		return false
	case .List_Display, .Tuple_Display, .Set_Display:
		for item in list_get(nd.a) {
			if uo_may_call_or_escape_mod(item, tag, init_sym_tag, init_safe) {
				return true
			}
		}
		return false
	case .Dict_Display:
		words := list_get(nd.a)
		for k := 0; k + 1 < len(words); k += 2 {
			if !is_dict_unpack_key(words[k]) && uo_may_call_or_escape_mod(words[k], tag, init_sym_tag, init_safe) {
				return true
			}
			if uo_may_call_or_escape_mod(words[k + 1], tag, init_sym_tag, init_safe) {
				return true
			}
		}
		return false
	case .If:
		if uo_may_call_or_escape_mod(nd.a, tag, init_sym_tag, init_safe) {
			return true
		}
		for s in list_get(nd.b) {
			if uo_may_call_or_escape_mod(s, tag, init_sym_tag, init_safe) {
				return true
			}
		}
		for s in list_get(nd.c) {
			if uo_may_call_or_escape_mod(s, tag, init_sym_tag, init_safe) {
				return true
			}
		}
		return false
	case .Try, .While, .For, .Del:
		return true
	}
	return true
}

ck_elide_unbound_globals :: proc() {
	if len(symbols) == 0 {
		return
	}
	nwords := (len(symbols) + 63) / 64
	mono := make([]u64, nwords, context.temp_allocator)
	ever_del := make([]bool, len(symbols), context.temp_allocator)

	for s, sid in symbols {
		if s.kind == .Global && s.glob == 0 && !ck_eval_globals {
			uo_set(mono, u32(sid))
		}
	}
	for nd in nodes {
		if nd.kind == .Del {
			for t in list_get(nd.a) {
				if nodes[t].kind == .Name && nodes[t].b != 0 && int(nodes[t].b) < len(symbols) {
					sym := nodes[t].b
					ever_del[sym] = true
					uo_clear(mono, sym)
				}
			}
		}
	}

	def_slot_sym := make(map[u32]u32, len(ck_tmpls) + 1, context.temp_allocator)
	for tm in ck_tmpls {
		if tm.slot && tm.slot_sym != 0 {
			def_slot_sym[tm.node] = tm.slot_sym
		}
	}

	// Index all `__canopy_init_m<T>` functions by symbol and tag.
	init_sym_tag := make(map[u32]int, 64, context.temp_allocator)
	init_tag_fi := make(map[int]int, 64, context.temp_allocator)
	init_tags := make([dynamic]int, 0, 64, context.temp_allocator)
	for fn, fi in ck_funcs {
		if fn.method != 0 {
			continue
		}
		if tag, ok := uo_parse_init_tag(intern_get(symbols[fn.sym].name)); ok {
			init_sym_tag[fn.sym] = tag
			if fn.inst >= 0 && fn.inst < len(ck_insts) {
				tm_sym := ck_tmpls[ck_insts[fn.inst].tmpl].sym
				if tm_sym != 0 {
					init_sym_tag[tm_sym] = tag
				}
			}
			if _, exists := init_tag_fi[tag]; !exists {
				init_tag_fi[tag] = fi
				append(&init_tags, tag)
			}
		}
	}

	// Build init call graph and detect init calls inside `try` blocks.
	init_edges := make(map[int][dynamic]int, len(init_tags) + 1, context.temp_allocator)
	try_tags := make(map[int]bool, 32, context.temp_allocator)
	for s in list_get(nodes[module_root].a) {
		uo_scan_init_calls(s, -1, false, &init_sym_tag, &init_edges, &try_tags)
	}
	for fn in ck_funcs {
		cur_tag := -1
		if fn.method == 0 {
			if t, ok := uo_parse_init_tag(intern_get(symbols[fn.sym].name)); ok {
				cur_tag = t
			}
		}
		for s in list_get(nodes[fn.node].c) {
			uo_scan_init_calls(s, cur_tag, false, &init_sym_tag, &init_edges, &try_tags)
		}
	}

	// Propagate `try_tags` transitively down `init_edges`.
	work := make([dynamic]int, 0, len(try_tags), context.temp_allocator)
	for t in try_tags {
		append(&work, t)
	}
	for wi := 0; wi < len(work); wi += 1 {
		u := work[wi]
		for v in init_edges[u] {
			if !try_tags[v] {
				try_tags[v] = true
				append(&work, v)
			}
		}
	}

	// Detect cycles in `init_edges` (any node that can reach itself in >= 1 step).
	in_cycle := make(map[int]bool, len(init_tags) + 1, context.temp_allocator)
	vis := make(map[int]bool, len(init_tags) + 1, context.temp_allocator)
	stack := make([dynamic]int, 0, 64, context.temp_allocator)
	for start in init_tags {
		clear(&vis)
		clear(&stack)
		for nxt in init_edges[start] {
			if nxt == start {
				in_cycle[start] = true
				break
			}
			if !vis[nxt] {
				vis[nxt] = true
				append(&stack, nxt)
			}
		}
		for len(stack) > 0 && !in_cycle[start] {
			cur := pop(&stack)
			for nxt in init_edges[cur] {
				if nxt == start {
					in_cycle[start] = true
					break
				}
				if !vis[nxt] {
					vis[nxt] = true
					append(&stack, nxt)
				}
			}
		}
	}

	init_safe := make(map[int]bool, len(init_tags) + 1, context.temp_allocator)
	for t in init_tags {
		if !in_cycle[t] && !try_tags[t] {
			init_safe[t] = true
		}
	}

	ctx := Uo_Ctx {
		nwords        = nwords,
		mono          = mono,
		def_slot_sym  = def_slot_sym,
		init_sym_tag  = init_sym_tag,
		init_safe     = init_safe,
		init_end_must = make(map[int][]u64, len(init_tags) + 1, context.temp_allocator),
		elide         = false,
	}

	// Step 1: Compute `always_bound`: top-level monotonic globals assigned unconditionally at module level
	// AND already bound at every top-level callsite in `ck_sites`.
	top_must := make([]u64, nwords, context.temp_allocator)
	_ = uo_walk_stmts(&ctx, list_get(nodes[module_root].a), top_must)
	always_bound := uo_clone(top_must)
	for site in ck_sites {
		for w in 0 ..< nwords {
			sw := site.assigned[w] if w < len(site.assigned) else u64(0)
			always_bound[w] &= sw
		}
	}

	// Step 2: Process safe `init_*` functions in post-order (dependencies first) so `init_end_must`
	// propagates across acyclic imports, and compute `mod_pre_bound[T]` for each safe module T.
	order := make([dynamic]int, 0, len(init_tags), context.temp_allocator)
	seen_ord := make(map[int]bool, len(init_tags) + 1, context.temp_allocator)
	visit_post :: proc(t: int, edges: ^map[int][dynamic]int, seen: ^map[int]bool, order: ^[dynamic]int) {
		if seen[t] {
			return
		}
		seen[t] = true
		for nxt in edges[t] {
			visit_post(nxt, edges, seen, order)
		}
		append(order, t)
	}
	for t in init_tags {
		visit_post(t, &init_edges, &seen_ord, &order)
	}

	mod_pre_bound := make(map[int][]u64, len(init_tags) + 1, context.temp_allocator)
	ctx.elide = true
	init_done := make([]bool, len(ck_funcs), context.temp_allocator)
	for t in order {
		fi, ok := init_tag_fi[t]
		if !ok {
			continue
		}
		init_done[fi] = true
		m := uo_clone(always_bound)
		stmts := list_get(nodes[ck_funcs[fi].node].c)
		inert := init_safe[t]
		pre := uo_clone(always_bound)
		dead := false
		for s in stmts {
			if dead {
				break
			}
			if inert && uo_may_call_or_escape_mod(s, t, &init_sym_tag, &init_safe) {
				inert = false
			}
			dead = uo_walk_stmt(&ctx, s, m)
			if inert && !dead {
				copy(pre, m)
			}
		}
		if init_safe[t] {
			ctx.init_end_must[t] = m
			mod_pre_bound[t] = pre
		}
	}

	// Step 3: Walk module top-level statements again with elision enabled.
	top_walk := make([]u64, nwords, context.temp_allocator)
	_ = uo_walk_stmts(&ctx, list_get(nodes[module_root].a), top_walk)

	// Step 4: Walk all remaining functions and methods with elision enabled.
	for fn, fi in ck_funcs {
		if init_done[fi] {
			continue
		}
		m := uo_clone(always_bound)
		if fn.method != 0 {
			cls_name := intern_get(classes[cmethods[fn.method].cls].name)
			if t, ok := uo_parse_mod_tag(cls_name); ok {
				if pre, has := mod_pre_bound[t]; has {
					uo_or(m, pre)
				}
			}
		} else {
			fname := intern_get(symbols[fn.sym].name)
			if t, ok := uo_parse_mod_tag(fname); ok {
				if pre, has := mod_pre_bound[t]; has {
					uo_or(m, pre)
				}
			}
		}
		_ = uo_walk_stmts(&ctx, list_get(nodes[fn.node].c), m)
	}

	// Step 5: Clear `needs_set_flag` on globals that no longer have any check, del, globals(), dir(), or Mod_Set user.
	still_needs := make([]bool, len(symbols), context.temp_allocator)
	for s, sid in symbols {
		if s.kind != .Global {
			continue
		}
		if ever_del[sid] || s.glob != 0 || ck_eval_globals {
			still_needs[sid] = true
			continue
		}
		if len(ck_dir_mods) > 0 {
			sname := intern_get(s.name)
			owner := 0
			if t, ok := uo_parse_mod_tag(sname); ok {
				owner = t
			} else if strings.has_prefix(sname, "__canopy_") || strings.has_prefix(sname, "__genexpr_") || strings.has_prefix(sname, "__comp_") {
				owner = -1
			}
			if owner >= 0 && ck_dir_mods[owner] {
				still_needs[sid] = true
			}
		}
	}
	for nd in nodes {
		if nd.kind == .Name && .Maybe_Unbound in nd.flags && nd.b != 0 && int(nd.b) < len(symbols) {
			still_needs[nd.b] = true
		}
		if nd.kind == .Call && nd.builtin == .Mod_Set {
			args := list_get(nd.b)
			if len(args) == 3 && nodes[args[2]].kind == .Name && nodes[args[2]].b != 0 && int(nodes[args[2]].b) < len(symbols) {
				sym := nodes[args[2]].b
				if !uo_has(always_bound, sym) {
					still_needs[sym] = true
				}
			}
		}
	}
	for &s, sid in symbols {
		if s.kind == .Global && s.needs_set_flag && !still_needs[sid] {
			s.needs_set_flag = false
		}
	}
}
