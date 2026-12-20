package main

import "core:fmt"
import "core:os"
import "core:strings"

// F7, "Where a module body runs" (docs/DESIGN.md). CPython runs a module body once, at the first import that EXECUTES. The loader expands a module body in place
// (modules_load.odin) when that import is at a fixed place of the flat program: an unconditional statement of a module that itself runs at a fixed place
// (rw_site, ld_visit_module). When the first import the loader meets is inside a function, an `if`, a loop or an `except` block, or inside the body of
// another module of this kind, the body cannot stay in place, so it becomes the function `__canopy_init_m<N>()`:
//   * its definitions (`def`, `class`) are lifted in front of the statement that holds the first import, as for a module imported inside a block;
//   * every other statement of the body is the body of the function, after `if __canopy_started_m<N>: return` and `__canopy_started_m<N> = True`
//     (the flag is set before the body runs, so an import of the module from inside its own body sees the partly run module, as in CPython);
//   * each assignment target of the body is marked Node_Flag.Global_Target (the module variables, as if the function said `global x`), and a placeholder
//     `x = None` in front of the function declares the variable for the checker (a variable that is only assigned in a function is undefined to it);
//   * every import of the module is the call `__canopy_init_m<N>()`, which does nothing from the second call on.
// A module whose body has no import-time effect (ld_inert) never needs this: it runs at the start of the program (ld_decide_hoists).

rw_dyn_body: bool // the statements being rewritten are the body of a module that runs inside its init function

rw_deferred:     int // > 0 while the body of a lambda or generator expression is rewritten: it runs later, not while the module is imported
ld_partial_count: int // the number of ld_unbound_read helper functions made so far
Ld_Pending_Dyn :: struct {
	mi:         int,
	insert_pos: int,
}
ld_pending_dyn:    [dynamic]Ld_Pending_Dyn
ld_defer_func_dyn: bool
ld_cur_out_len:    int

// F7, a name read from a module that is still running (a circular import). A read at module level, in a module that runs in place inside the body of the
// module it reads, happens while that module's body has stopped at the import: a name the module binds after the import statement is not bound yet.
// CPython raises AttributeError there (catchable, and getattr with a default and hasattr see it as missing); canopy does the same with the text of CPython.
// Reads inside a function, a lambda or a generator expression run later, so they stay the plain global (and the checker's own rules apply).
rw_attr_unbound :: proc(target: int, name: u32) -> bool {
	rec := ld_modules[target]
	if !rec.expanding || rec.dyn || rw_in_func != 0 || rw_deferred != 0 || rw_dyn_body || ld_modules[rw_mi].dyn {
		return false
	}
	exp, found := rec.exports[name]
	return found && exp.order > rec.progress
}

// A function with no parameters and no annotation whose body raises AttributeError(text), put in front of the enclosing statement of the flat program, and
// the call of it. The two unreachable `return`s of different types give the call a mixed type, which the checker accepts wherever the read stood
// (`+ 1`, `.upper()`, an argument), so the program still compiles and the read raises where python3 raises.
ld_unbound_read :: proc(pos: u32, text: string) -> u32 {
	name := intern(fmt.aprintf("__canopy_partial_%d", ld_partial_count))
	ld_partial_count += 1
	body := []u32{
		ld_raise_node(pos, "AttributeError", text),
		node_add(Node{kind = .Return, pos = pos, a = p_int_node(pos, 0)}),
		node_add(Node{kind = .Return, pos = pos, a = node_add(Node{kind = .Str_Lit, pos = pos, a = intern("")})}),
	}
	def := node_add(Node{kind = .Func_Def, pos = pos, a = name, c = list_add(body)})
	append(&ld_pre, def)
	callee := node_add(Node{kind = .Name, pos = pos, a = name})
	return node_add(Node{kind = .Call, pos = pos, a = callee})
}

// Same as ld_unbound_read, for a PEP 810 lazy import of an uncompilable Lib module: raises ImportError if actually read.
ld_lazy_err_read :: proc(pos: u32, text: string) -> u32 {
	name := intern(fmt.aprintf("__canopy_partial_%d", ld_partial_count))
	ld_partial_count += 1
	body := []u32{
		ld_raise_node(pos, "ImportError", text),
		node_add(Node{kind = .Return, pos = pos, a = p_int_node(pos, 0)}),
		node_add(Node{kind = .Return, pos = pos, a = node_add(Node{kind = .Str_Lit, pos = pos, a = intern("")})}),
	}
	def := node_add(Node{kind = .Func_Def, pos = pos, a = name, c = list_add(body)})
	append(&ld_native_pre, def)
	callee := node_add(Node{kind = .Name, pos = pos, a = name})
	return node_add(Node{kind = .Call, pos = pos, a = callee})
}

// Same as ld_lazy_err_read, for a name that a failed guarded try/except ImportError import would have bound: raises NameError if actually read.
ld_name_err_read :: proc(pos: u32, text: string) -> u32 {
	name := intern(fmt.aprintf("__canopy_partial_%d", ld_partial_count))
	ld_partial_count += 1
	body := []u32{
		ld_raise_node(pos, "NameError", text),
		node_add(Node{kind = .Return, pos = pos, a = p_int_node(pos, 0)}),
		node_add(Node{kind = .Return, pos = pos, a = node_add(Node{kind = .Str_Lit, pos = pos, a = intern("")})}),
	}
	def := node_add(Node{kind = .Func_Def, pos = pos, a = name, c = list_add(body)})
	append(&ld_native_pre, def)
	callee := node_add(Node{kind = .Name, pos = pos, a = name})
	return node_add(Node{kind = .Call, pos = pos, a = callee})
}

// `m.name(...)` where the read of m.name raises: the call is the raise (CPython evaluates the callee first, so the arguments never run).
rw_callee_unbound :: proc(n: u32) -> bool {
	nd := nodes[n]
	callee := nodes[nd.a]
	if callee.kind != .Attribute || callee.b == u32(Name_Id.Dunder_Name) {
		return false
	}
	target, is_module := rw_module_ref(callee.a)
	if !is_module || !rw_attr_unbound(target, callee.b) {
		return false
	}
	read := ld_unbound_read(nd.pos, ld_attr_text(ld_modules[target], callee.b, true))
	nodes[n] = nodes[read]
	return true
}

// `getattr(m, "name")`, `getattr(m, "name", default)` and `hasattr(m, "name")` where m is a module (it is no value in canopy) and the name is a literal:
// decided here, like `m.name`. A name the module does not bind yet, or never binds, is missing (the default, False, or CPython's AttributeError).
rw_module_getattr :: proc(n: u32) -> bool {
	nd := nodes[n]
	callee := nodes[nd.a]
	if callee.kind != .Name || rw_is_shadow(callee.a) || len(list_get(nd.c)) != 0 {
		return false
	}
	is_get := callee.a == intern("getattr")
	is_has := callee.a == intern("hasattr")
	args := list_get(nd.b)
	if !(is_get && (len(args) == 2 || len(args) == 3)) && !(is_has && len(args) == 2) {
		return false
	}
	if nodes[args[1]].kind != .Str_Lit {
		return false
	}
	target, is_module := rw_module_ref(args[0])
	if !is_module {
		return false
	}
	name := nodes[args[1]].a
	rec := ld_modules[target]
	_, exported := rec.exports[name]
	_, child := ld_child_module(target, name)
	_, dynamic_attr := rec.exports[intern("__getattr__")]
	if rec.self_replaced || rec.has_dyn_attrs || name == u32(Name_Id.Dunder_Name) || (!exported && (child || dynamic_attr)) {
		return false
	}
	present := exported && !rw_attr_unbound(target, name)
	if exported && rw_attr_check(target, name) {
		flag := node_add(Node{kind = .Name, pos = nd.pos, a = ld_bound_name(target, name)})
		if is_has {
			nodes[n] = nodes[flag]
			return true
		}
		if len(args) == 2 {
			nodes[n] = Node{kind = .Attribute, pos = nd.pos, a = args[0], b = name}
			rw_expr(n)
			return true
		}
		value := node_add(Node{kind = .Name, pos = nd.pos, a = rec.exports[name].mangled})
		rw_expr(args[2])
		nodes[n] = Node{kind = .If_Exp, pos = nd.pos, a = flag, b = value, c = args[2]}
		return true
	}
	if is_has {
		nodes[n] = Node{kind = .Bool_Lit, pos = nd.pos, a = present ? 1 : 0}
		return true
	}
	if present {
		nodes[n] = Node{kind = .Attribute, pos = nd.pos, a = args[0], b = name}
		rw_expr(n)
		return true
	}
	if len(args) == 3 {
		rw_expr(args[2])
		nodes[n] = nodes[args[2]]
		return true
	}
	read := ld_unbound_read(nd.pos, ld_attr_text(rec, name, rec.expanding))
	nodes[n] = nodes[read]
	return true
}

// The annotation of each `x: T = v` of a module body that runs in its init function (assignment node -> annotation node). The checker sees a plain
// assignment to the module variable; the warnings pass declares the module variable with the annotation (w_collect_annotations), so -Wannotation
// warns for these modules as it does for the ones that run in place. A bare `x: T` (no value) is still dropped.
ld_dyn_annotation: map[u32]u32

// F7, circular imports through a module whose body runs at the first import that executes (it is the function `__canopy_init_m<N>`), "Where a module body
// runs" in docs/DESIGN.md. Which of the two modules is partly run when the other reads it is decided at run time there, so the module keeps a flag for each of
// its module variables, `__canopy_bound_m<N>_<name>`: false at the start, set to true right after the statement of its body that binds the name. A read of such a
// name by a module of the same cycle is `name if flag else <CPython's error>`, and `from m import name` is `if flag: pass else: raise ImportError(...)`.
// Only a module that is in a cycle has the flags. A name bound by a `def` or a `class` has none (the definitions are lifted out of the body).
ld_bound_name :: proc(mi: int, name: u32) -> u32 {
	return intern(fmt.aprintf("__canopy_bound_m%d_%s", ld_tag(mi), intern_get(name)))
}

ld_has_name :: proc(list: []u32, name: u32) -> bool {
	for item in list {
		if item == name {
			return true
		}
	}
	return false
}

ld_reach_ready: bool

ld_reach_n:     int

ld_reach_words: int

ld_reach_bits:  []u64

ld_cycle_flags: []bool

Ld_Reach_Ctx :: struct {
	n:              int,
	words:          int,
	adj:            [][]int,
	back_importers: [][]int,
	bits:           []u64,
	cycle_flags:    []bool,
}

ld_reach_worker :: proc(worker_id: int, start: int, end: int, user_data: rawptr) {
	_ = worker_id
	ctx := (^Ld_Reach_Ctx)(user_data)
	queue := make([dynamic]int, 0, 64, context.temp_allocator)
	for src in start ..< end {
		row := ctx.bits[src * ctx.words:(src + 1) * ctx.words]
		clear(&queue)
		row[src >> 6] |= u64(1) << u64(src & 63)
		append(&queue, src)
		head := 0
		for head < len(queue) {
			u := queue[head]
			head += 1
			for t in ctx.adj[u] {
				w := t >> 6
				bit := u64(1) << u64(t & 63)
				if (row[w] & bit) == 0 {
					row[w] |= bit
					append(&queue, t)
				}
			}
		}
		in_cyc := false
		for u in ctx.back_importers[src] {
			if (row[u >> 6] & (u64(1) << u64(u & 63))) != 0 {
				in_cyc = true
				break
			}
		}
		ctx.cycle_flags[src] = in_cyc
	}
}

// Precompute module-level import reachability and import-cycle membership in parallel once `ld_fixpoint` ends.
ld_build_reach_cache :: proc() {
	n := len(ld_modules)
	if n <= 1 {
		ld_reach_ready = false
		return
	}
	words := (n + 63) / 64
	adj_dyn := make([][dynamic]int, n, context.temp_allocator)
	back_dyn := make([][dynamic]int, n, context.temp_allocator)
	seen_edge := make(map[u64]struct{}, n * 4, context.temp_allocator)

	for u in 0 ..< n {
		for stmt in ld_modules[u].sites {
			site := ld_sites[stmt]
			for t in site.chain {
				if t >= 0 && t < n && !ld_is_ancestor(t, u) {
					key := u64(u) << 32 | u64(t)
					if key not_in seen_edge {
						seen_edge[key] = {}
						append(&adj_dyn[u], t)
					}
					if t != u {
						bkey := u64(t) << 32 | u64(u) | (u64(1) << 63)
						if bkey not_in seen_edge {
							seen_edge[bkey] = {}
							append(&back_dyn[t], u)
						}
					}
				}
			}
			for b in site.binds {
				if b.target >= 0 && b.target < n && b.target != u {
					bkey := u64(b.target) << 32 | u64(u) | (u64(1) << 63)
					if bkey not_in seen_edge {
						seen_edge[bkey] = {}
						append(&back_dyn[b.target], u)
					}
				}
			}
		}
	}
	for _, site in ld_sites {
		if site.func != 0 && site.mi >= 0 && site.mi < n {
			for b in site.binds {
				if b.target >= 0 && b.target < n && b.target != site.mi {
					bkey := u64(b.target) << 32 | u64(site.mi) | (u64(1) << 63)
					if bkey not_in seen_edge {
						seen_edge[bkey] = {}
						append(&back_dyn[b.target], site.mi)
					}
				}
			}
		}
	}

	adj := make([][]int, n, context.temp_allocator)
	back := make([][]int, n, context.temp_allocator)
	for i in 0 ..< n {
		adj[i] = adj_dyn[i][:]
		back[i] = back_dyn[i][:]
	}

	ld_reach_n = n
	ld_reach_words = words
	ld_reach_bits = make([]u64, n * words)
	ld_cycle_flags = make([]bool, n)

	ctx := Ld_Reach_Ctx {
		n              = n,
		words          = words,
		adj            = adj,
		back_importers = back,
		bits           = ld_reach_bits,
		cycle_flags    = ld_cycle_flags,
	}
	par_for(n, 16, 8, .Stage, &ctx, ld_reach_worker)
	par_reset_stage()
	ld_reach_ready = true
}

// Does module `mi` reach any module `u != mi` that imports from `mi` (including child modules importing from ancestor package `mi`)?
ld_in_cycle :: proc(mi: int) -> bool {
	if ld_reach_ready && mi >= 0 && mi < ld_reach_n {
		return ld_cycle_flags[mi]
	}
	seen := make(map[int]bool, 8, context.temp_allocator)
	ld_reaches(mi, -1, &seen)
	for u in seen {
		if u == mi {
			continue
		}
		for stmt in ld_modules[u].sites {
			site := ld_sites[stmt]
			for b in site.binds {
				if b.target == mi {
					return true
				}
			}
			for t in site.chain {
				if t == mi && !ld_is_ancestor(t, u) {
					return true
				}
			}
		}
	}
	for _, site in ld_sites {
		if site.func != 0 && site.mi != mi && seen[site.mi] {
			for b in site.binds {
				if b.target == mi {
					return true
				}
			}
		}
	}
	return false
}

// `flag = False` in front of the init function of the module, and `flag = True` (a write of the module variable) after a statement that binds the name.
ld_bound_decl :: proc(pos: u32, mi: int, name: u32) -> u32 {
	return node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = ld_bound_name(mi, name)}), b = node_add(Node{kind = .Bool_Lit, pos = pos, a = 0})})
}

ld_bound_set :: proc(pos: u32, mi: int, name: u32) -> u32 {
	target := node_add(Node{kind = .Name, pos = pos, a = ld_bound_name(mi, name), flags = {.Global_Target}})
	return node_add(Node{kind = .Assign, pos = pos, a = target, b = node_add(Node{kind = .Bool_Lit, pos = pos, a = 1})})
}

// Is `name` a module variable of module `target` whose binding has to be asked at run time by the module being rewritten? `target` runs its body in its
// init function, is in a cycle of imports, and the module being rewritten is one of the modules it imports.
rw_attr_check :: proc(target: int, name: u32) -> bool {
	rec := ld_modules[target]
	if !rec.dyn || target == rw_mi {
		return false
	}
	exp, found := rec.exports[name]
	if !found || exp.kind != .Global || !ld_in_cycle(target) {
		return false
	}
	seen := make(map[int]bool, 8, context.temp_allocator)
	return ld_reaches(target, rw_mi, &seen)
}

// `if flag: pass else: raise ImportError(text)`: the check of `from m import name` that may run while m is partly run.
ld_import_check :: proc(pos: u32, target: int, name: u32, text: string) -> u32 {
	flag := node_add(Node{kind = .Name, pos = pos, a = ld_bound_name(target, name)})
	pass := node_add(Node{kind = .Pass, pos = pos})
	return node_add(Node{kind = .If, pos = pos, a = flag, b = list_add([]u32{pass}), c = list_add([]u32{ld_raise_node(pos, "ImportError", text)})})
}

// `m.name` read where m may be partly run: `name if flag else <the AttributeError>`.
rw_checked_attr :: proc(n: u32, target: int, name: u32) -> bool {
	if !rw_attr_check(target, name) {
		return false
	}
	nd := nodes[n]
	rec := ld_modules[target]
	flag := node_add(Node{kind = .Name, pos = nd.pos, a = ld_bound_name(target, name)})
	value := node_add(Node{kind = .Name, pos = nd.pos, a = rec.exports[name].mangled})
	read := ld_unbound_read(nd.pos, ld_attr_text(rec, name, true))
	nodes[n] = Node{kind = .If_Exp, pos = nd.pos, a = flag, b = value, c = read}
	return true
}

ld_call_node :: proc(pos: u32, name: u32) -> u32 {
	callee := node_add(Node{kind = .Name, pos = pos, a = name})
	call := node_add(Node{kind = .Call, pos = pos, a = callee})
	return node_add(Node{kind = .Expr_Stmt, pos = pos, a = call})
}

// Is `target` among the modules that `from` imports, directly or through the modules they import (module level imports only)?
ld_reaches :: proc(from: int, target: int, seen: ^map[int]bool) -> bool {
	if ld_reach_ready && target >= 0 && from >= 0 && from < ld_reach_n && target < ld_reach_n {
		return (ld_reach_bits[from * ld_reach_words + (target >> 6)] & (u64(1) << u64(target & 63))) != 0
	}
	if from == target {
		return true
	}
	if seen[from] {
		return false
	}
	seen[from] = true
	for stmt in ld_modules[from].sites {
		for t in ld_sites[stmt].chain {
			if ld_is_ancestor(t, from) {
				continue
			}
			if ld_reaches(t, target, seen) {
				return true
			}
		}
	}
	return false
}

ld_flag_target :: proc(t: u32, names: ^[dynamic]u32) {
	nd := nodes[t]
	#partial switch nd.kind {
	case .Name:
		nodes[t].flags += {.Global_Target}
		for known in names {
			if known == nd.a {
				return
			}
		}
		append(names, nd.a)
	case .Starred:
		ld_flag_target(nd.a, names)
	case .Tuple_Display, .List_Display:
		for item in list_get(nd.a) {
			ld_flag_target(item, names)
		}
	}
}

ld_flag_list :: proc(ref: u32, names: ^[dynamic]u32) {
	for s in list_get(ref) {
		ld_flag_stmt(s, names)
	}
}

// Mark the names a statement of a module body binds. `x: T = v` becomes `x = v` and `x: T` a `pass` (a variable of a function cannot be annotated
// as the module variable the checker already knows).
ld_flag_stmt :: proc(s: u32, names: ^[dynamic]u32) {
	nd := nodes[s]
	#partial switch nd.kind {
	case .Assign:
		ld_flag_target(nd.a, names)
		for t in list_get(nd.c) {
			ld_flag_target(t, names)
		}
	case .Ann_Assign:
		if nd.c != 0 {
			ld_dyn_annotation[s] = nd.b
			nodes[s] = Node{kind = .Assign, pos = nd.pos, a = nd.a, b = nd.c}
			ld_flag_target(nd.a, names)
		} else {
			nodes[s] = Node{kind = .Pass, pos = nd.pos}
		}
	case .Aug_Assign:
		ld_flag_target(nd.a, names)
	case .For:
		ld_flag_target(nd.a, names)
		ld_flag_list(nd.c, names)
	case .If:
		ld_flag_list(nd.b, names)
		ld_flag_list(nd.c, names)
	case .While:
		ld_flag_list(nd.b, names)
	case .Try:
		ld_flag_list(nd.a, names)
		for h in list_get(nd.b) {
			ld_flag_list(nodes[h].c, names)
		}
		ld_flag_list(nd.c, names)
		ld_flag_list(nd.d, names)
	}
}

// Rewrite the body of module `mi` into its init function and put the function (with the definitions and placeholders it needs) into ld_pre, where
// the enclosing top-level statement of the flat program emits them in front of itself.
ld_expand_dynamic :: proc(mi: int) {
	if ld_modules[mi].dyn && !ld_modules[mi].dyn_pending {
		return
	}
	ld_modules[mi].dyn = true
	ld_modules[mi].dyn_pending = false
	ld_modules[mi].expanded = true
	ld_modules[mi].expanding = true
	ld_modules[mi].dyn_name = intern(fmt.aprintf("__canopy_init_m%d", ld_tag(mi)))
	ld_modules[mi].dyn_flag = intern(fmt.aprintf("__canopy_started_m%d", ld_tag(mi)))
	saved_mi := rw_mi
	saved_func := rw_in_func
	saved_shadow := rw_shadow
	saved_f := rw_f
	saved_bound_top := rw_bound_top
	saved_cond := rw_cond
	saved_dyn := rw_dyn_body
	rw_mi = mi
	rw_in_func = 0
	rw_shadow = make([dynamic]u32, 0, 16)
	rw_f = Rw_Fscope{}
	rw_bound_top = make(map[u32]bool, 32, context.temp_allocator)
	rw_cond = 0
	rw_dyn_body = true
	mark := len(ld_pre)
	body := make([dynamic]u32, 0, 16)
	if mi > 0 {
		mpos := nodes[ld_modules[mi].root].pos
		mrec := ld_modules[mi]
		m_origin := mrec.path if !mrec.is_namespace else ""
		m_dir := mrec.dir if mrec.is_package else ""
		mk := node_add(Node{kind = .Call, pos = mpos, a = node_add(Node{kind = .Name, pos = mpos, a = intern("__canopy_mkmod")}), b = list_add([]u32{
			node_add(Node{kind = .Str_Lit, pos = mpos, a = intern(ld_shown_name(mi))}),
			node_add(Node{kind = .Str_Lit, pos = mpos, a = intern(m_origin)}),
			node_add(Node{kind = .Str_Lit, pos = mpos, a = intern(m_dir)}),
			node_add(Node{kind = .Str_Lit, pos = mpos, a = intern(mrec.pkg)}),
		})})
		append(&body, node_add(Node{kind = .Expr_Stmt, pos = mpos, a = mk}))
	}
	ld_emit_self_replaced_meta(mi, &body)
	for stmt, i in list_get(nodes[ld_modules[mi].root].a) {
		ld_modules[mi].progress = i
		sync_items := make([dynamic]Ld_Sync_Item, 0, 2, context.temp_allocator)
		ld_collect_sync_items(mi, stmt, &sync_items)
		sync_pos := nodes[stmt].pos
		sync_typing_nm: u32 = 0
		if ld_modules[mi].name_text == "typing" {
			sn := nodes[stmt]
			cand: u32 = 0
			if sn.kind == .Func_Def || sn.kind == .Class_Def {
				cand = sn.a
			} else if sn.kind == .Assign && nodes[sn.a].kind == .Name {
				cand = nodes[sn.a].a
			}
			if cand != 0 {
				ct := intern_get(cand)
				if ct == "_type_check" || ct == "_generic_class_getitem" || ct == "_generic_init_subclass" || ct == "Unpack" || ct == "ClassVar" || ct == "get_origin" || ct == "Any" {
					sync_typing_nm = cand
				}
			}
		}
		ld_rw_top(stmt, &body, 1)
		if len(sync_items) > 0 {
			ld_emit_sync_items(mi, sync_pos, sync_items[:], &body)
		}
		if sync_typing_nm != 0 {
			if ren, ok := ld_modules[mi].rename[sync_typing_nm]; ok {
				pos := nodes[stmt].pos
				mk := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("__canopy_mkmod")}), b = list_add([]u32{node_add(Node{kind = .Str_Lit, pos = pos, a = intern("typing")})})})
				sa := node_add(Node{kind = .Call, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = intern("setattr")}), b = list_add([]u32{mk, node_add(Node{kind = .Str_Lit, pos = pos, a = sync_typing_nm}), node_add(Node{kind = .Name, pos = pos, a = ren})})})
				append(&body, node_add(Node{kind = .Expr_Stmt, pos = pos, a = sa}))
			}
		}
	}
	if mi > 0 && ld_modules[mi].sync_mod_obj {
		mpos := nodes[ld_modules[mi].root].pos
		call := node_add(Node{kind = .Name, pos = mpos, a = intern("__canopy_selfmod")})
		rw_module_value(call, mi)
		append(&body, node_add(Node{kind = .Expr_Stmt, pos = mpos, a = call}))
	}
	rw_mi = saved_mi
	rw_in_func = saved_func
	rw_shadow = saved_shadow
	rw_f = saved_f
	rw_bound_top = saved_bound_top
	rw_cond = saved_cond
	rw_dyn_body = saved_dyn
	ld_modules[mi].expanding = false

	pos := nodes[ld_modules[mi].root].pos
	names := make([dynamic]u32, 0, 16, context.temp_allocator)
	cyclic := ld_in_cycle(mi)
	bound := make([dynamic]u32, 0, len(body) + 4, context.temp_allocator)
	for s in body {
		own := make([dynamic]u32, 0, 4, context.temp_allocator)
		ld_flag_stmt(s, &own)
		append(&bound, s)
		for nm in own {
			if !ld_has_name(names[:], nm) {
				append(&names, nm)
			}
			if original, known := ld_display_names[nm]; cyclic && known {
				if exp, found := ld_modules[mi].exports[original]; found && exp.kind == .Global {
					append(&bound, ld_bound_set(pos, mi, original))
				}
			}
		}
	}
	defined := make(map[u32]bool, 16, context.temp_allocator)
	for d in ld_pre[mark:] {
		if nodes[d].kind == .Class_Def {
			defined[nodes[d].a] = true
		}
	}
	flag := ld_modules[mi].dyn_flag
	placeholders := make([dynamic]u32, 0, len(names) + 2, context.temp_allocator)
	append(&placeholders, node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = flag}), b = node_add(Node{kind = .Bool_Lit, pos = pos, a = 0})}))
	if cyclic {
		for nm in ld_modules[mi].export_order {
			if exp, found := ld_modules[mi].exports[nm]; found && exp.kind == .Global {
				append(&placeholders, ld_bound_decl(pos, mi, nm))
			}
		}
	}
	own_prefix := fmt.tprintf("__canopy_m%d_", ld_tag(mi))
	for nm in names {
		if defined[nm] {
			continue
		}
		nm_text := intern_get(nm)
		if strings.has_prefix(nm_text, "__canopy_m") && !strings.has_prefix(nm_text, own_prefix) {
			continue
		}
		append(&placeholders, node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = nm}), b = node_add(Node{kind = .None_Lit, pos = pos})}))
	}
	stmts := make([dynamic]u32, 0, len(body) + 2, context.temp_allocator)
	ret := node_add(Node{kind = .Return, pos = pos})
	guard := node_add(Node{kind = .If, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = flag}), b = list_add([]u32{ret})})
	set_target := node_add(Node{kind = .Name, pos = pos, a = flag, flags = {.Global_Target}})
	set := node_add(Node{kind = .Assign, pos = pos, a = set_target, b = node_add(Node{kind = .Bool_Lit, pos = pos, a = 1})})
	append(&stmts, guard, set)
	if len(bound) > 0 {
		// A body that raises leaves the module not imported (CPython removes it from sys.modules and what it bound goes with it), so the next import
		// runs the body again: the handler undoes the started flag and the bound flags and raises the exception again.
		undo := make([dynamic]u32, 0, 4, context.temp_allocator)
		unset := node_add(Node{kind = .Name, pos = pos, a = flag, flags = {.Global_Target}})
		append(&undo, node_add(Node{kind = .Assign, pos = pos, a = unset, b = node_add(Node{kind = .Bool_Lit, pos = pos, a = 0})}))
		if cyclic {
			for nm in ld_modules[mi].export_order {
				if exp, found := ld_modules[mi].exports[nm]; found && exp.kind == .Global {
					reset := node_add(Node{kind = .Name, pos = pos, a = ld_bound_name(mi, nm), flags = {.Global_Target}})
					append(&undo, node_add(Node{kind = .Assign, pos = pos, a = reset, b = node_add(Node{kind = .Bool_Lit, pos = pos, a = 0})}))
				}
			}
		}
		append(&undo, node_add(Node{kind = .Raise, pos = pos}))
		any_exc := node_add(Node{kind = .Name, pos = pos, a = intern("BaseException")})
		handler := node_add(Node{kind = .Except_Handler, pos = pos, a = any_exc, c = list_add(undo[:])})
		append(&stmts, node_add(Node{kind = .Try, pos = pos, a = list_add(bound[:]), b = list_add([]u32{handler})}))
	}
	init_def := node_add(Node{kind = .Func_Def, pos = pos, a = ld_modules[mi].dyn_name, c = list_add(stmts[:]), d = node_add(Node{kind = .None_Lit, pos = pos})})
	// The placeholders and the init function go in front of the module's own definitions: the checker checks the init function first, so a module
	// variable that the body assigns has its final type, not the placeholder's None, when the module's functions are checked (no -Wannotation warning).
	defs := make([dynamic]u32, 0, len(ld_pre) - mark, context.temp_allocator)
	append(&defs, ..ld_pre[mark:])
	resize(&ld_pre, mark)
	append(&ld_pre, ..placeholders[:])
	append(&ld_pre, init_def)
	append(&ld_pre, ..defs[:])
}

// python3 3.15.3: a name asked of a module that is still running (a circular import). A top-level module whose file is in the script directory
// (sys.path[0]) gets the 'consider renaming' hint instead of the 'partially initialized' text (checked with python3 3.15.3 on a module and a package).
ld_partial_text :: proc(rec: Loaded_Module, attr: u32) -> string {
	in_script_dir, shown := ld_shadow_view(rec)
	if in_script_dir {
		return fmt.aprintf("cannot import name '%s' from '%s' (consider renaming '%s' if it has the same name as a library you intended to import)", intern_get(attr), rec.name_text, shown)
	}
	return fmt.aprintf("cannot import name '%s' from partially initialized module '%s' (most likely due to a circular import) (%s)", intern_get(attr), rec.name_text, shown)
}

// Is the module a top-level file of the script directory (sys.path[0]), which CPython suspects of shadowing a library, and the absolute path it shows?
// CPython prints the absolute path with symlinks resolved (the module's __file__); rec.path is the path as the loader found it.
ld_shadow_view :: proc(rec: Loaded_Module) -> (bool, string) {
	in_script_dir := false
	if !strings.contains(rec.name_text, ".") {
		in_script_dir = ld_dir_of(rec.path) == ld_root_dir || (rec.is_package && ld_dir_of(rec.dir) == ld_root_dir)
	}
	shown := rec.path
	if absolute, err := os.get_absolute_path(rec.path, context.allocator); err == nil {
		shown = absolute
	}
	return in_script_dir, shown
}

// python3 3.15.3: the AttributeError of `module.name` for a name the module does not have. A module that is still running (a circular import)
// says so, with the same 'consider renaming' hint as the ImportError for a file of the script directory; a module that has run completely does not.
ld_attr_text :: proc(rec: Loaded_Module, attr: u32, partial: bool) -> string {
	if !partial {
		return fmt.aprintf("module '%s' has no attribute '%s'", rec.name_text, intern_get(attr))
	}
	in_script_dir, shown := ld_shadow_view(rec)
	if in_script_dir {
		return fmt.aprintf("module '%s' has no attribute '%s' (consider renaming '%s' if it has the same name as a library you intended to import)", rec.name_text, intern_get(attr), shown)
	}
	return fmt.aprintf("partially initialized module '%s' from '%s' has no attribute '%s' (most likely due to a circular import)", rec.name_text, shown, intern_get(attr))
}

// The statements of an import that stops at an ImportError: the names it would have copied are declared (None) so that the rest of the module still compiles.
ld_declare_copies :: proc(stmt: u32, out: ^[dynamic]u32) {
	info := ld_stmt_info[stmt]
	pos := nodes[stmt].pos
	for pair in info.copies {
		append(out, node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = pair[0]}), b = node_add(Node{kind = .None_Lit, pos = pos})}))
	}
	for c in info.calls {
		append(out, node_add(Node{kind = .Assign, pos = pos, a = node_add(Node{kind = .Name, pos = pos, a = c[0]}), b = node_add(Node{kind = .None_Lit, pos = pos})}))
	}
}

// An import of module `t` at module level of the flat program (`rw_site`): run its body in place when the import is at a fixed place, else call its init function.
ld_visit_module :: proc(t: int, out: ^[dynamic]u32, depth: int, pos: u32) {
	rec := &ld_modules[t]
	if rec.hoist || t == rw_mi {
		return
	}
	if rec.dyn {
		if rec.dyn_pending && !ld_defer_func_dyn {
			ld_expand_dynamic(t)
		}
		append(out, ld_call_node(pos, rec.dyn_name))
		return
	}
	if rec.expanded {
		return
	}
	if rw_in_func == 0 && !rw_dyn_body && rw_cond == 0 {
		ld_run_module(t, out, depth)
		return
	}
	ld_expand_dynamic(t)
	append(out, ld_call_node(pos, rec.dyn_name))
}

// An import of module `t` inside a function: the body ran before when the module was expanded in place earlier in the text, else its init function is called.
ld_visit_module_func :: proc(t: int, out: ^[dynamic]u32, pos: u32) {
	rec := &ld_modules[t]
	if rec.hoist || t == rw_mi {
		return
	}
	if rec.dyn {
		if rec.dyn_pending && !ld_defer_func_dyn {
			ld_expand_dynamic(t)
		}
	} else {
		if rec.expanded {
			return
		}
		if ld_defer_func_dyn {
			rec.dyn = true
			rec.expanded = true
			rec.dyn_pending = true
			rec.dyn_name = intern(fmt.aprintf("__canopy_init_m%d", ld_tag(t)))
			rec.dyn_flag = intern(fmt.aprintf("__canopy_started_m%d", ld_tag(t)))
			append(&ld_pending_dyn, Ld_Pending_Dyn{mi = t, insert_pos = ld_cur_out_len})
		} else {
			ld_expand_dynamic(t)
		}
	}
	append(out, ld_call_node(pos, rec.dyn_name))
}
