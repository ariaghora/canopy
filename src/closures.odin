package main

import "core:fmt"
import "core:slice"
import "core:strings"

// ===========================================================================================================
// Closure conversion (F8). Runs at the end of parse(), on the tree of one source file, before any other stage.
//
// The checker and the emitter know module-level functions only. A nested `def`, a lambda that uses a variable of its
// enclosing function and the `nonlocal` statement are therefore rewritten here into constructs they already support, plus
// the three hidden builtins `__canopy_closure`, `__canopy_cell` and `__canopy_cell_get` (docs/DESIGN.md "Closures, cells,
// decorators and descriptors").
//
//   scopes      every function body and every lambda is a scope. A name is local to the scope that binds it (a parameter, an
//               assignment, a `for` target, a nested `def`, an import), except a name declared `global` or `nonlocal`. A comprehension
//               variable belongs to the comprehension only. A name that a scope uses and does not bind is FREE; it is captured when
//               an enclosing function scope binds it (the nearest one, skipping scopes that declare it global), else it is a module
//               name or a builtin and stays as it is.
//   by value    a captured variable that never changes after the nested function can see it is copied into the closure: a parameter
//               that is never assigned, or a local with one binding that is a plain top-level `x = e` of the function before the first
//               statement that creates a capturing function. The owner's code is not touched (so `self` stays a plain parameter).
//   in a cell   every other captured variable (assigned again, assigned by `nonlocal`, or bound by a `def`, which is how a nested
//               function calls itself) lives in a cell: a one-item list made by `__canopy_cell()`; the owner keeps it in the hidden
//               local `__canopy_cl_<name>`. A read is `__canopy_cell_get(cell, "<l|f><name>")` (NameError / UnboundLocalError when the
//               cell is empty), a write is `cell[0] = v`.
//   lifting     a nested `def` becomes a module-level function `__canopy_fn<N>_<name>` whose first parameter is the environment
//               `__canopy_env` (a tuple with one cell or value per free name) and whose first statements bind the free names back to
//               locals. The `def` statement becomes `name = __canopy_closure(<function>, (env...), (defaults...), "qualname")`;
//               the defaults are evaluated there, once per execution of the `def`, as in CPython. A lambda with free names becomes
//               `__canopy_closure(lambda __canopy_env, params: body', env, defaults, "qualname")` where the body reads the
//               environment directly. The lifted functions go in front of the module-level statement that holds the function.
//   global      `global x` is removed; the assignments to x in that scope get Node_Flag.Global_Target, which the checker reads.
//
// Keyword-only defaults that are not constants travel in the closure's defaults tuple (PF_CLOSURE_KW); an import that binds a captured
// name is repeated in the nested function (a module is not a value); `del` and `:=` of a cell are __canopy_cell_del / __canopy_cell_set;
// comprehensions and module-level lambdas that need an enclosing function are made defs first (closures_lift.odin).
// Not supported (compile errors): `nonlocal` with no binding, a comprehension variable captured by a comprehension that is not lifted
// (an assignment expression in it, or a class body), an import that binds several different things to one captured name.
// ===========================================================================================================

Cv_Scope :: struct {
	parent:      int,
	node:        u32, // the Func_Def or Lambda node
	is_lambda:   bool,
	is_comp:     bool, // hoisted comprehension/genexp scope (Node_Flag.Comp_Scope)
	qual:        string, // __qualname__
	top_idx:     int, // index, in the parent's body, of the top-level statement that holds this scope
	locals:      map[u32]bool,
	is_param:    map[u32]bool,
	bind_count:  map[u32]int, // binding sites in the scope's own code (a parameter's entry binding is not counted)
	simple_bind: map[u32]int, // top-level statement index of a plain `x = e` binding
	glob:        map[u32]bool,
	nonl:        map[u32]bool,
	comp_walrus: map[u32]bool, // walrus targets inside a hoisted comprehension/genexp that bind in the enclosing non-comp scope
	refs:        map[u32]bool,
	unres:       map[u32]bool, // names used by the scope or by a nested one and not local to the scope
	free:        [dynamic]u32, // captured names, sorted by interned id; the position is the index in the environment
	free_set:    map[u32]bool,
	captured:    map[u32]bool, // names of this scope that a nested scope captures
	nonl_target: map[u32]bool, // names of this scope that a nested scope assigns through `nonlocal`
	first_cap:   map[u32]int, // first top-level statement that holds a scope capturing the name
	cells:       map[u32]bool, // captured names that live in a cell
	imp_count:   map[u32]int, // import statements of the scope's own code that bind the name
	imp_src:     map[u32]u32, // the first import statement (an Import or Import_From node) that binds the name
	imp_pair:    map[u32]int, // the index, in the word list of that statement, of the (name, alias) pair that binds it
	imp_copy:    map[u32]bool, // names that the scope binds by repeating an import of an enclosing function
	imp_diff:    map[u32]bool, // names that two import statements of the scope bind to different things
	shadow:      [dynamic]u32, // comprehension variables in scope where the scope was created
	children:    [dynamic]int,
}

@(thread_local) cv_scopes:      [dynamic]^Cv_Scope
@(thread_local) cv_scope_of:    map[u32]int
@(thread_local) cv_si:          int // the scope being walked
@(thread_local) cv_top:         int // index of the top-level statement being walked in the current def
@(thread_local) cv_shadow:      [dynamic]u32 // comprehension variables in scope
@(thread_local) cv_lifted:      [dynamic]u32 // lifted Func_Def nodes of the current top-level function
@(thread_local) cv_counter:     int
@(thread_local) cv_rewriting:   bool
@(thread_local) cv_unknown:     bool
@(thread_local) cv_unknown_pos: u32
@(thread_local) cv_dyn_lambda:  map[u32]bool // lambdas with a default that is evaluated each time the lambda expression runs
@(thread_local) cv_any_dyn:     bool

cv_new_scope :: proc(parent: int, node: u32, is_lambda: bool, qual: string) -> int {
	sc := new(Cv_Scope)
	sc.parent = parent
	sc.node = node
	sc.is_lambda = is_lambda
	sc.is_comp = !is_lambda && (.Comp_Scope in nodes[node].flags)
	sc.qual = qual
	sc.locals = make(map[u32]bool)
	sc.is_param = make(map[u32]bool)
	sc.bind_count = make(map[u32]int)
	sc.simple_bind = make(map[u32]int)
	sc.glob = make(map[u32]bool)
	sc.nonl = make(map[u32]bool)
	sc.comp_walrus = make(map[u32]bool)
	sc.refs = make(map[u32]bool)
	sc.unres = make(map[u32]bool)
	sc.free_set = make(map[u32]bool)
	sc.captured = make(map[u32]bool)
	sc.nonl_target = make(map[u32]bool)
	sc.first_cap = make(map[u32]int)
	sc.cells = make(map[u32]bool)
	sc.imp_count = make(map[u32]int)
	sc.imp_src = make(map[u32]u32)
	sc.imp_pair = make(map[u32]int)
	sc.imp_copy = make(map[u32]bool)
	sc.imp_diff = make(map[u32]bool)
	append(&cv_scopes, sc)
	idx := len(cv_scopes) - 1
	cv_scope_of[node] = idx
	return idx
}

cv_sorted :: proc(m: map[u32]bool) -> [dynamic]u32 {
	keys := make([dynamic]u32, 0, len(m), context.temp_allocator)
	for k in m {
		append(&keys, k)
	}
	slice.sort_by(keys[:], proc(a, b: u32) -> bool {
		return intern_get(a) < intern_get(b)
	})
	return keys
}

cv_list :: proc(items: []u32) -> u32 {
	if len(items) == 0 {
		return 0
	}
	return list_add(items)
}

cv_int :: proc(pos: u32, v: int) -> u32 {
	return p_int_node(pos, i64(v))
}

cv_str :: proc(pos: u32, text: string) -> u32 {
	return p_mk(.Str_Lit, pos, intern(text))
}

cv_call :: proc(pos: u32, callee: string, args: ..u32) -> u32 {
	return p_mk(.Call, pos, p_mk(.Name, pos, intern(callee)), cv_list(args))
}

cv_env_id :: proc() -> u32 {
	return intern("__canopy_env")
}

cv_cell_id :: proc(name: u32) -> u32 {
	return intern(strings.concatenate({"__canopy_cl_", intern_get(name)}, context.temp_allocator))
}

// The scope that a name used in scope `si` and not bound there refers to: the nearest enclosing scope that binds it, -1 for a module
// name, a builtin or a name that an enclosing scope declares global.
cv_resolve :: proc(si: int, name: u32) -> int {
	a := cv_scopes[si].parent
	for a >= 0 {
		sc := cv_scopes[a]
		if sc.glob[name] {
			return -1
		}
		if sc.locals[name] {
			return a
		}
		a = sc.parent
	}
	return -1
}

cv_free_index :: proc(sc: ^Cv_Scope, name: u32) -> int {
	for f, i in sc.free {
		if f == name {
			return i
		}
	}
	return -1
}

// ---------------------------------------------------------------------------
// Analysis: scopes, bindings, uses
// ---------------------------------------------------------------------------

cv_bind :: proc(name: u32, simple: int) {
	sc := cv_scopes[cv_si]
	sc.locals[name] = true
	sc.bind_count[name] += 1
	if simple >= 0 {
		sc.simple_bind[name] = simple
	}
}

cv_an_target :: proc(t: u32, simple: int) {
	tn := nodes[t]
	#partial switch tn.kind {
	case .Name:
		cv_bind(tn.a, simple)
	case .Tuple_Display, .List_Display:
		for e in list_get(tn.a) {
			cv_an_target(e, -1)
		}
	case .Starred:
		cv_an_target(tn.a, -1)
	case:
		cv_expr(t)
	}
}

cv_an_block :: proc(ref: u32, top: bool) {
	for s, i in list_get(ref) {
		if top {
			cv_top = i
		}
		cv_an_stmt(s, top)
	}
}

cv_an_stmt :: proc(s: u32, top: bool) {
	nd := nodes[s]
	sc := cv_scopes[cv_si]
	#partial switch nd.kind {
	case .Pass:
		if nd.a == 1 {
			for nm in list_get(nd.b) {
				sc.glob[nm] = true
			}
		} else if nd.a == 2 {
			for nm in list_get(nd.b) {
				sc.nonl[nm] = true
			}
		}
	case .Break, .Continue:
	case .Expr_Stmt:
		cv_expr(nd.a)
	case .Assign:
		cv_expr(nd.b)
		simple := -1
		if top && nodes[nd.a].kind == .Name && len(list_get(nd.c)) == 0 {
			simple = cv_top
		}
		cv_an_target(nd.a, simple)
		for t in list_get(nd.c) {
			cv_an_target(t, -1)
		}
	case .Ann_Assign:
		if nd.c != 0 {
			cv_expr(nd.c)
		}
		if nodes[nd.a].kind == .Name {
			if nd.c != 0 {
				simple := cv_top if top else -1
				cv_bind(nodes[nd.a].a, simple)
			} else {
				sc.locals[nodes[nd.a].a] = true
			}
		}
	case .Aug_Assign:
		cv_expr(nd.b)
		if nodes[nd.a].kind == .Name {
			cv_bind(nodes[nd.a].a, -1)
		} else {
			cv_expr(nd.a)
		}
	case .If:
		cv_expr(nd.a)
		cv_an_block(nd.b, false)
		cv_an_block(nd.c, false)
	case .While:
		cv_expr(nd.a)
		cv_an_block(nd.b, false)
	case .For:
		cv_expr(nd.b)
		cv_an_target(nd.a, -1)
		cv_an_block(nd.c, false)
	case .Return:
		cv_expr(nd.a)
	case .Raise:
		cv_expr(nd.a)
		cv_expr(nd.b)
	case .Assert:
		cv_expr(nd.a)
		cv_expr(nd.b)
	case .Del:
		for t in list_get(nd.a) {
			if nodes[t].kind == .Name {
				cv_bind(nodes[t].a, -1)
			} else {
				cv_expr(t)
			}
		}
	case .Try:
		cv_an_block(nd.a, false)
		for h in list_get(nd.b) {
			cv_expr(nodes[h].a)
			cv_an_block(nodes[h].c, false)
		}
		cv_an_block(nd.c, false)
		cv_an_block(nd.d, false)
	case .Import:
		words := list_get(nd.a)
		for i := 0; i + 1 < len(words); i += 2 {
			name := cv_import_name(words[i], words[i + 1])
			cv_bind(name, -1)
			cv_note_import(name, s, i)
		}
	case .Import_From:
		words := list_get(nd.c)
		for i := 0; i + 1 < len(words); i += 2 {
			name := words[i + 1] if words[i + 1] != 0 else words[i]
			cv_bind(name, -1)
			cv_note_import(name, s, i)
		}
	case .Func_Def:
		params := list_get(nd.b)
		for k := 0; k + 2 < len(params); k += 3 {
			_, dflt := param_split(params[k + 1])
			cv_expr(dflt)
		}
		cv_bind(nd.a, -1)
		qual := strings.concatenate({sc.qual, cv_qual_sep(sc), display_name(nd.a)})
		if rtc_body_name(nd.a) {
			rtc_add_qualname(s, qual)
		}
		_ = cv_build(cv_si, s, qual)
	case:
		cv_unknown = true
		cv_unknown_pos = nd.pos
	}
}

// `import a.b.c` binds `a`; `import a.b as c` binds `c`.
cv_import_name :: proc(module: u32, alias: u32) -> u32 {
	if alias != 0 {
		return alias
	}
	text := intern_get(module)
	if dot := strings.index_byte(text, '.'); dot >= 0 {
		return intern(text[:dot])
	}
	return module
}

// The statement `s` (an Import or Import_From node) binds `name` in the scope being walked; `pair` indexes its word list.
cv_note_import :: proc(name: u32, s: u32, pair: int) {
	sc := cv_scopes[cv_si]
	sc.imp_count[name] += 1
	if first, seen := sc.imp_src[name]; seen {
		if !cv_same_import(first, sc.imp_pair[name], s, pair) {
			sc.imp_diff[name] = true
		}
	} else {
		sc.imp_src[name] = s
		sc.imp_pair[name] = pair
	}
}

// Do the pair `p1` of the import statement `s1` and the pair `p2` of `s2` import the same thing under the same name?
cv_same_import :: proc(s1: u32, p1: int, s2: u32, p2: int) -> bool {
	a, b := nodes[s1], nodes[s2]
	if a.kind != b.kind {
		return false
	}
	if a.kind == .Import {
		w1, w2 := list_get(a.a), list_get(b.a)
		return w1[p1] == w2[p2] && w1[p1 + 1] == w2[p2 + 1]
	}
	w1, w2 := list_get(a.c), list_get(b.c)
	return a.a == b.a && a.b == b.b && w1[p1] == w2[p2] && w1[p1 + 1] == w2[p2 + 1]
}

// Does the scope bind `name` only by one import (or by the repeat of one)? A nested function then repeats the import instead of capturing.
cv_import_scope :: proc(sc: ^Cv_Scope, name: u32) -> bool {
	if sc.imp_copy[name] {
		return true
	}
	return sc.locals[name] && !sc.is_param[name] && sc.imp_count[name] > 0 && sc.imp_count[name] == sc.bind_count[name] && !sc.imp_diff[name]
}

// The import statement that binds `name` in a scope that repeats an import: one (name, alias) pair of the original statement.
cv_import_copy :: proc(sc: ^Cv_Scope, name: u32) -> u32 {
	st := nodes[sc.imp_src[name]]
	i := sc.imp_pair[name]
	if st.kind == .Import {
		words := list_get(st.a)
		st.a = list_add([]u32{words[i], words[i + 1]})
	} else {
		words := list_get(st.c)
		st.c = list_add([]u32{words[i], words[i + 1]})
	}
	return node_add(st)
}

cv_expr :: proc(n: u32) {
	if n == 0 {
		return
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit:
	case .Name:
		cv_name(n)
	case .Unary, .Attribute, .Starred:
		cv_expr(nd.a)
	case .Binary, .Bool_Op, .Subscript, .Super:
		cv_expr(nd.a)
		cv_expr(nd.b)
	case .Compare:
		cv_expr(nd.a)
		words := list_get(nd.b)
		for i := 1; i < len(words); i += 2 {
			cv_expr(words[i])
		}
	case .If_Exp, .Slice:
		cv_expr(nd.a)
		cv_expr(nd.b)
		cv_expr(nd.c)
	case .Call:
		cv_expr(nd.a)
		for arg in list_get(nd.b) {
			cv_expr(arg)
		}
		kws := list_get(nd.c)
		for i := 1; i < len(kws); i += 2 {
			cv_expr(kws[i])
		}
	case .List_Display, .Tuple_Display, .Set_Display:
		for e in list_get(nd.a) {
			cv_expr(e)
		}
	case .Dict_Display:
		for e in list_get(nd.a) {
			cv_expr(e)
		}
	case .List_Comp, .Gen_Exp:
		mark := len(cv_shadow)
		for cl in list_get(nd.b) {
			cf := nodes[cl]
			cv_expr(cf.b)
			append(&cv_shadow, nodes[cf.a].a)
			for cond in list_get(cf.c) {
				cv_expr(cond)
			}
		}
		cv_expr(nd.a)
		resize(&cv_shadow, mark)
	case .Lambda:
		cv_lambda(n)
	case .Walrus:
		// `(name := value)` binds the name in the scope being walked (also inside a comprehension: CPython binds it in the enclosing scope)
		cv_expr(nd.b)
		if !cv_rewriting {
			nm := nodes[nd.a].a
			if cv_scopes[cv_si].is_comp {
				k := cv_si
				for k >= 0 && cv_scopes[k].is_comp {
					cv_scopes[k].comp_walrus[nm] = true
					k = cv_scopes[k].parent
				}
				if k >= 0 {
					cv_scopes[k].comp_walrus[nm] = true
				}
			} else {
				cv_bind(nm, -1)
			}
		} else {
			cv_rw_walrus(n)
		}
	case:
		cv_unknown = true
		cv_unknown_pos = nd.pos
	}
}

// The rewriting of `(name := value)`: a global target is flagged, a target that lives in a cell becomes `__canopy_cell_set(cell, value)`.
cv_rw_walrus :: proc(n: u32) {
	nd := nodes[n]
	name := nodes[nd.a].a
	if cv_scopes[cv_si].glob[name] {
		nodes[nd.a].flags += {.Global_Target}
		return
	}
	if is_cell, _ := cv_cell_info(name); is_cell {
		call := cv_call(nd.pos, "__canopy_cell_set", cv_cell_ref(cv_si, name, nd.pos), nd.b)
		nodes[n] = nodes[call]
	}
}

cv_build :: proc(parent: int, node: u32, qual: string) -> int {
	nd := nodes[node]
	is_lambda := nd.kind == .Lambda
	si := cv_new_scope(parent, node, is_lambda, qual)
	sc := cv_scopes[si]
	if parent >= 0 {
		sc.top_idx = cv_top
		append(&cv_scopes[parent].children, si)
	}
	append(&sc.shadow, ..cv_shadow[:])
	saved_si, saved_top, saved_shadow := cv_si, cv_top, cv_shadow
	cv_shadow = make([dynamic]u32, 0, 4, context.temp_allocator)
	cv_si = si
	params := list_get(nd.a if is_lambda else nd.b)
	for k := 0; k + 2 < len(params); k += 3 {
		sc.locals[params[k]] = true
		sc.is_param[params[k]] = true
	}
	if is_lambda {
		cv_top = 0
		cv_expr(nd.b)
	} else {
		cv_an_block(nd.c, true)
	}
	cv_si, cv_top, cv_shadow = saved_si, saved_top, saved_shadow
	return si
}

cv_name :: proc(n: u32) {
	name := nodes[n].a
	if !cv_rewriting {
		for sh in cv_shadow {
			if sh == name {
				return
			}
		}
		cv_scopes[cv_si].refs[name] = true
		return
	}
	cv_name_rw(n)
}

cv_lambda :: proc(n: u32) {
	nd := nodes[n]
	params := list_get(nd.a)
	for k := 0; k + 2 < len(params); k += 3 {
		_, dflt := param_split(params[k + 1])
		cv_expr(dflt)
		if dflt != 0 && !cv_rewriting && !p_default_is_const(dflt) {
			cv_dyn_lambda[n] = true
			cv_any_dyn = true
		}
	}
	if !cv_rewriting {
		_ = cv_build(cv_si, n, strings.concatenate({cv_scopes[cv_si].qual, ".<locals>.<lambda>"}))
		return
	}
	c := cv_scope_of[n]
	saved := cv_si
	cv_si = c
	cv_expr(nd.b)
	cv_si = saved
	csc := cv_scopes[c]
	if len(csc.free) == 0 && len(csc.imp_copy) == 0 && !cv_dyn_lambda[n] {
		return
	}
	newparams, dflts := cv_lift_params(params, nd.pos, false)
	fn: u32
	if len(csc.imp_copy) > 0 {
		// a lambda that uses a name its enclosing function binds by an import becomes a lifted def that repeats the import (a lambda
		// body is an expression and cannot hold the statement)
		stmts := make([dynamic]u32, 0, 4, context.temp_allocator)
		for nm in cv_sorted(csc.imp_copy) {
			append(&stmts, cv_import_copy(csc, nm))
		}
		append(&stmts, node_add(Node{kind = .Return, pos = nodes[nd.b].pos, a = nd.b}))
		lifted := intern(fmt.tprintf("__canopy_fn%d_lambda", cv_counter))
		cv_counter += 1
		def := node_add(Node{kind = .Func_Def, pos = nd.pos, a = lifted, b = list_add(newparams[:]), c = list_add(stmts[:])})
		append(&cv_lifted, def)
		fn = p_mk(.Name, nd.pos, lifted)
	} else {
		fn = node_add(Node{kind = .Lambda, pos = nd.pos, a = list_add(newparams[:]), b = nd.b})
	}
	call := cv_closure_call(nd.pos, fn, c, dflts[:], csc.qual)
	nodes[n] = nodes[call]
}

// The parameter list of a lifted function or lambda: the environment first, then the parameters with their positional defaults taken out (they
// are evaluated where the closure is made, in the enclosing scope, and travel in the closure's defaults tuple). Flags (keyword-only, `*args`,
// `**kwargs`, positional-only) stay. A keyword-only default is read by the function's thunk, so it must be a constant.
cv_lift_params :: proc(params: []u32, pos: u32, rewrite: bool) -> (newparams: [dynamic]u32, dflts: [dynamic]u32) {
	newparams = make([dynamic]u32, 0, len(params) + 3, context.temp_allocator)
	dflts = make([dynamic]u32, 0, 4, context.temp_allocator)
	kwdflts := make([dynamic]u32, 0, 2, context.temp_allocator)
	append(&newparams, cv_env_id(), 0, 0)
	for k := 0; k + 2 < len(params); k += 3 {
		word := params[k + 1]
		flags := param_flags(word)
		annotation, dflt := param_split(word)
		if dflt != 0 {
			if flags & (PF_KWONLY | PF_VARARGS | PF_VARKW) == 0 {
				if rewrite {
					cv_expr(dflt)
				}
				append(&dflts, dflt)
				dflt = 0
			} else if !p_default_is_const(dflt) {
				// a keyword-only default that is not a constant is evaluated where the closure is made, like a positional one, and travels
				// in the closure's defaults tuple after the positional ones; the parameter stays keyword-only without a default of its own
				if rewrite {
					cv_expr(dflt)
				}
				append(&kwdflts, dflt)
				dflt = 0
				flags |= PF_CLOSURE_KW
			}
		}
		new_word := annotation
		if flags != 0 || dflt != 0 {
			new_word = node_add(Node{kind = .Param_Default, pos = pos, a = annotation, b = dflt, c = flags})
		}
		append(&newparams, params[k], new_word, 0)
	}
	append(&dflts, ..kwdflts[:])
	return
}

// ---------------------------------------------------------------------------
// Resolution: who captures what, by value or in a cell
// ---------------------------------------------------------------------------

cv_finish :: proc(si: int) {
	sc := cv_scopes[si]
	// The names this scope declares global or nonlocal leave `locals` BEFORE the children are finished: cv_resolve looks at `locals`, and a
	// scope that only declares a name nonlocal does not own it. Finishing the children first made a nested function that captures such a name
	// resolve it to this scope, which then built a fresh cell over the one it received (NameError: cannot access free variable).
	for nm in sc.glob {
		_, _ = delete_key(&sc.locals, nm)
	}
	for nm in sc.nonl {
		_, _ = delete_key(&sc.locals, nm)
		sc.refs[nm] = true
	}
	if !sc.is_comp {
		for nm in sc.comp_walrus {
			if !sc.glob[nm] && !sc.nonl[nm] {
				sc.locals[nm] = true
				_, _ = delete_key(&sc.simple_bind, nm)
				sc.bind_count[nm] += 2
			}
		}
	} else {
		for nm in sc.comp_walrus {
			owner := sc.parent
			for owner >= 0 && cv_scopes[owner].is_comp {
				owner = cv_scopes[owner].parent
			}
			if owner < 0 || cv_scopes[owner].glob[nm] {
				sc.glob[nm] = true
				_, _ = delete_key(&sc.locals, nm)
			} else {
				sc.nonl[nm] = true
				_, _ = delete_key(&sc.locals, nm)
				sc.refs[nm] = true
			}
		}
	}
	// A name that an enclosing function binds only by an import is not captured: this scope repeats the import. A module is the same object
	// however often it is imported, and it is not a value that a cell or the environment could hold.
	for nm in cv_sorted(sc.refs) {
		if sc.locals[nm] || sc.nonl[nm] || sc.glob[nm] {
			continue
		}
		owner := cv_resolve(si, nm)
		if owner >= 0 && cv_import_scope(cv_scopes[owner], nm) {
			osc := cv_scopes[owner]
			sc.locals[nm] = true
			sc.imp_copy[nm] = true
			sc.imp_src[nm] = osc.imp_src[nm]
			sc.imp_pair[nm] = osc.imp_pair[nm]
		}
	}
	for c in sc.children {
		cv_finish(c)
	}
	for nm in sc.refs {
		sc.unres[nm] = true
	}
	for c in sc.children {
		for nm in cv_scopes[c].unres {
			sc.unres[nm] = true
		}
	}
	for nm in sc.locals {
		_, _ = delete_key(&sc.unres, nm)
	}
	for nm in sc.glob {
		_, _ = delete_key(&sc.unres, nm)
	}
	pos := nodes[sc.node].pos
	for nm in sc.nonl {
		if cv_resolve(si, nm) < 0 {
			fatal(pos, "no binding for nonlocal '%s' found", intern_get(nm))
		}
	}
	for nm in sc.shadow {
		if sc.unres[nm] {
			fatal(pos, "closures over a comprehension variable are not supported: the nested function or lambda uses '%s', a variable of an enclosing comprehension", intern_get(nm))
		}
	}
	for nm in cv_sorted(sc.unres) {
		owner := cv_resolve(si, nm)
		if owner < 0 {
			continue
		}
		append(&sc.free, nm)
		sc.free_set[nm] = true
		osc := cv_scopes[owner]
		osc.captured[nm] = true
		if sc.nonl[nm] {
			osc.nonl_target[nm] = true
		}
		x := si
		for cv_scopes[x].parent != owner {
			x = cv_scopes[x].parent
		}
		idx := cv_scopes[x].top_idx
		if cur, found := osc.first_cap[nm]; !found || idx < cur {
			osc.first_cap[nm] = idx
		}
	}
}

cv_modes :: proc(si: int) {
	sc := cv_scopes[si]
	for nm in sc.captured {
		by_value := false
		if sc.nonl_target[nm] {
			by_value = false
		} else if sc.is_param[nm] {
			by_value = sc.bind_count[nm] == 0
		} else if sc.bind_count[nm] == 1 {
			if idx, found := sc.simple_bind[nm]; found && idx < sc.first_cap[nm] {
				by_value = true
			}
		}
		if !by_value {
			sc.cells[nm] = true
		}
	}
	for c in sc.children {
		cv_modes(c)
	}
}

// ---------------------------------------------------------------------------
// Rewriting
// ---------------------------------------------------------------------------

// Is `name`, as seen from the current scope, a captured variable that lives in a cell? `free`: it belongs to an enclosing scope.
cv_cell_info :: proc(name: u32) -> (is_cell: bool, free: bool) {
	sc := cv_scopes[cv_si]
	if sc.locals[name] {
		return sc.cells[name], false
	}
	if sc.free_set[name] {
		owner := cv_resolve(cv_si, name)
		return cv_scopes[owner].cells[name], true
	}
	return false, false
}

// The expression that holds the cell of `name` in scope `si`.
cv_cell_ref :: proc(si: int, name: u32, pos: u32) -> u32 {
	sc := cv_scopes[si]
	if sc.is_lambda {
		return p_mk(.Subscript, pos, p_mk(.Name, pos, cv_env_id()), cv_int(pos, cv_free_index(sc, name)))
	}
	return p_mk(.Name, pos, cv_cell_id(name))
}

// The expression that holds the value of a by-value captured `name` in scope `si`.
cv_value_ref :: proc(si: int, name: u32, pos: u32) -> u32 {
	sc := cv_scopes[si]
	if sc.is_lambda && sc.free_set[name] {
		return p_mk(.Subscript, pos, p_mk(.Name, pos, cv_env_id()), cv_int(pos, cv_free_index(sc, name)))
	}
	return p_mk(.Name, pos, name)
}

cv_cell_get :: proc(pos: u32, name: u32, label: string) -> u32 {
	return cv_call(pos, "__canopy_cell_get", cv_cell_ref(cv_si, name, pos), cv_str(pos, strings.concatenate({label, intern_get(name)}, context.temp_allocator)))
}

cv_name_rw :: proc(n: u32) {
	nd := nodes[n]
	for sh in cv_shadow {
		if sh == nd.a {
			return
		}
	}
	sc := cv_scopes[cv_si]
	if !sc.locals[nd.a] && !sc.free_set[nd.a] {
		return
	}
	is_cell, is_free := cv_cell_info(nd.a)
	if is_cell {
		// (the node array is read after the call: the call appends nodes)
		got := cv_cell_get(nd.pos, nd.a, "f" if is_free else "l")
		nodes[n] = nodes[got]
		return
	}
	if is_free && sc.is_lambda {
		ref := cv_value_ref(cv_si, nd.a, nd.pos)
		nodes[n] = nodes[ref]
	}
}

cv_rw_target :: proc(t: u32) {
	tn := nodes[t]
	#partial switch tn.kind {
	case .Name:
		if cv_scopes[cv_si].glob[tn.a] {
			nodes[t].flags += {.Global_Target}
			return
		}
		is_cell, _ := cv_cell_info(tn.a)
		if is_cell {
			nodes[t] = Node{kind = .Subscript, pos = tn.pos, a = cv_cell_ref(cv_si, tn.a, tn.pos), b = cv_int(tn.pos, 0)}
		}
	case .Tuple_Display, .List_Display:
		for e in list_get(tn.a) {
			cv_rw_target(e)
		}
	case .Starred:
		cv_rw_target(tn.a)
	case:
		cv_expr(t)
	}
}

cv_rw_block :: proc(ref: u32) -> u32 {
	if ref == 0 {
		return 0
	}
	out := make([dynamic]u32, 0, 8, context.temp_allocator)
	for s in list_get(ref) {
		cv_rw_stmt(s, &out)
	}
	if len(out) == 0 {
		append(&out, p_mk(.Pass, 0))
	}
	return list_add(out[:])
}

cv_rw_stmt :: proc(s: u32, out: ^[dynamic]u32) {
	nd := nodes[s]
	#partial switch nd.kind {
	case .Pass:
		if nd.a == 0 {
			append(out, s)
		}
	case .Expr_Stmt:
		cv_expr(nd.a)
		append(out, s)
	case .Assign:
		cv_expr(nd.b)
		cv_rw_target(nd.a)
		for t in list_get(nd.c) {
			cv_rw_target(t)
		}
		append(out, s)
	case .Ann_Assign:
		cv_expr(nd.c)
		is_cell := false
		if nodes[nd.a].kind == .Name {
			is_cell, _ = cv_cell_info(nodes[nd.a].a)
		}
		if !is_cell {
			append(out, s)
		} else if nd.c != 0 {
			cv_rw_target(nd.a)
			nodes[s] = Node{kind = .Assign, pos = nd.pos, a = nd.a, b = nd.c}
			append(out, s)
		}
	case .Aug_Assign:
		cv_expr(nd.b)
		if nodes[nd.a].kind == .Name {
			name := nodes[nd.a].a
			is_cell, is_free := cv_cell_info(name)
			if is_cell {
				// the read raises NameError / UnboundLocalError when the cell is empty
				append(out, p_mk(.Expr_Stmt, nd.pos, cv_cell_get(nd.pos, name, "f" if is_free else "l")))
			}
		}
		cv_rw_target(nd.a)
		append(out, s)
	case .If:
		cv_expr(nd.a)
		nodes[s].b = cv_rw_block(nd.b)
		nodes[s].c = cv_rw_block(nd.c)
		append(out, s)
	case .While:
		cv_expr(nd.a)
		nodes[s].b = cv_rw_block(nd.b)
		append(out, s)
	case .For:
		cv_expr(nd.b)
		body := cv_rw_block(nd.c)
		tn := nodes[nd.a]
		is_cell := false
		if tn.kind == .Name {
			is_cell, _ = cv_cell_info(tn.a)
		}
		if is_cell {
			// `for x in it` with x in a cell: the loop assigns a hidden name and the body copies it into the cell
			hid := intern(fmt.tprintf("__canopy_cv%d", cv_counter))
			cv_counter += 1
			target := p_mk(.Name, tn.pos, tn.a)
			cv_rw_target(target)
			copy_stmt := node_add(Node{kind = .Assign, pos = tn.pos, a = target, b = p_mk(.Name, tn.pos, hid)})
			stmts := make([dynamic]u32, 0, 8, context.temp_allocator)
			append(&stmts, copy_stmt)
			append(&stmts, ..list_get(body))
			body = list_add(stmts[:])
			nodes[nd.a].a = hid
		} else {
			cv_rw_target(nd.a)
		}
		nodes[s].c = body
		append(out, s)
	case .Return:
		cv_expr(nd.a)
		append(out, s)
	case .Raise, .Assert:
		cv_expr(nd.a)
		cv_expr(nd.b)
		append(out, s)
	case .Del:
		pending := make([dynamic]u32, 0, 4, context.temp_allocator)
		any_cell := false
		for t in list_get(nd.a) {
			if nodes[t].kind == .Name {
				if is_cell, is_free := cv_cell_info(nodes[t].a); is_cell {
					// `del x` of a captured variable that lives in a cell empties the cell (CPython's DELETE_DEREF)
					any_cell = true
					if len(pending) > 0 {
						append(out, node_add(Node{kind = .Del, pos = nd.pos, a = list_add(pending[:])}))
						clear(&pending)
					}
					name := nodes[t].a
					label := "f" if is_free else "l"
					append(out, p_mk(.Expr_Stmt, nd.pos, cv_call(nd.pos, "__canopy_cell_del", cv_cell_ref(cv_si, name, nd.pos), cv_str(nd.pos, strings.concatenate({label, intern_get(name)}, context.temp_allocator)))))
					continue
				}
			} else {
				cv_expr(t)
			}
			append(&pending, t)
		}
		if !any_cell {
			append(out, s)
		} else if len(pending) > 0 {
			append(out, node_add(Node{kind = .Del, pos = nd.pos, a = list_add(pending[:])}))
		}
	case .Try:
		nodes[s].a = cv_rw_block(nd.a)
		for h in list_get(nd.b) {
			cv_expr(nodes[h].a)
			body := cv_rw_block(nodes[h].c)
			nodes[h].c = body
			if name := nodes[h].b; name != 0 {
				if is_cell, is_free := cv_cell_info(name); is_cell {
					// the name of `except E as name` is unbound when the handler ends (CPython: `name = None; del name`), and a closure
					// that captured it sees that
					hpos := nodes[h].pos
					store := node_add(Node{kind = .Subscript, pos = hpos, a = cv_cell_ref(cv_si, name, hpos), b = cv_int(hpos, 0)})
					set_none := node_add(Node{kind = .Assign, pos = hpos, a = store, b = p_mk(.None_Lit, hpos)})
					label := "f" if is_free else "l"
					del := p_mk(.Expr_Stmt, hpos, cv_call(hpos, "__canopy_cell_del", cv_cell_ref(cv_si, name, hpos), cv_str(hpos, strings.concatenate({label, intern_get(name)}, context.temp_allocator))))
					cleanup := list_add([]u32{set_none, del})
					wrap := node_add(Node{kind = .Try, pos = hpos, a = body, d = cleanup})
					wrapped := list_add([]u32{wrap})
					nodes[h].c = wrapped
				}
			}
		}
		nodes[s].c = cv_rw_block(nd.c)
		nodes[s].d = cv_rw_block(nd.d)
		append(out, s)
	case .Import:
		words := list_get(nd.a)
		for i := 0; i + 1 < len(words); i += 2 {
			cv_check_import_name(nd.pos, cv_import_name(words[i], words[i + 1]))
		}
		append(out, s)
	case .Import_From:
		words := list_get(nd.c)
		// random.py: `global _sha512` and then `from _sha2 import sha512 as _sha512` in the function: the import binds the module variable.
		// The statement binds a local temporary and an assignment to the global follows it.
		post := make([dynamic]u32, 0, 2, context.temp_allocator)
		fresh := make([dynamic]u32, 0, len(words), context.temp_allocator)
		for i := 0; i + 1 < len(words); i += 2 {
			bound := words[i + 1] if words[i + 1] != 0 else words[i]
			if nd.d != 1 && cv_scopes[cv_si].glob[bound] {
				tmp := intern(strings.concatenate({"__canopy_gl_", intern_get(bound)}, context.temp_allocator))
				append(&fresh, words[i], tmp)
				target := node_add(Node{kind = .Name, pos = nd.pos, a = bound, flags = {.Global_Target}})
				value := node_add(Node{kind = .Name, pos = nd.pos, a = tmp})
				append(&post, node_add(Node{kind = .Assign, pos = nd.pos, a = target, b = value}))
				continue
			}
			if nd.d != 1 {
				if is_cell, _ := cv_cell_info(bound); is_cell {
					cv_counter += 1
					tmp := intern(fmt.tprintf("__canopy_ic%d_%s", cv_counter, intern_get(bound)))
					append(&fresh, words[i], tmp)
					call := cv_call(nd.pos, "__canopy_cell_set", cv_cell_ref(cv_si, bound, nd.pos), node_add(Node{kind = .Name, pos = nd.pos, a = tmp}))
					append(&post, p_mk(.Expr_Stmt, nd.pos, call))
					continue
				}
			}
			append(&fresh, words[i], words[i + 1])
			cv_check_import_name(nd.pos, bound)
		}
		if len(post) > 0 {
			nodes[s].c = list_add(fresh[:])
		}
		append(out, s)
		append(out, ..post[:])
	case .Func_Def:
		name := nd.a
		call := cv_lift(s)
		target := p_mk(.Name, nd.pos, name)
		cv_rw_target(target)
		append(out, node_add(Node{kind = .Assign, pos = nd.pos, a = target, b = call}))
	case:
		append(out, s)
	}
}

cv_check_import_name :: proc(pos: u32, name: u32) {
	if is_cell, _ := cv_cell_info(name); is_cell {
		fatal(pos, "an import that binds '%s', which a nested function uses, is not supported", intern_get(name))
	}
}

cv_closure_call :: proc(pos: u32, fn: u32, child: int, dflts: []u32, qual: string) -> u32 {
	csc := cv_scopes[child]
	env := make([dynamic]u32, 0, len(csc.free), context.temp_allocator)
	for nm in csc.free {
		owner := cv_resolve(child, nm)
		if cv_scopes[owner].cells[nm] {
			append(&env, cv_cell_ref(cv_si, nm, pos))
		} else {
			append(&env, cv_value_ref(cv_si, nm, pos))
		}
	}
	env_tuple := p_mk(.Tuple_Display, pos, cv_list(env[:]))
	dflt_tuple := p_mk(.Tuple_Display, pos, cv_list(dflts))
	return cv_call(pos, "__canopy_closure", fn, env_tuple, dflt_tuple, cv_str(pos, qual))
}

// The statements that start a scope: the free names bound back from the environment, then the cells of the scope's own captured variables.
cv_prologue :: proc(si: int, pos: u32, out: ^[dynamic]u32) {
	sc := cv_scopes[si]
	for nm in cv_sorted(sc.imp_copy) {
		append(out, cv_import_copy(sc, nm))
	}
	for nm, i in sc.free {
		owner := cv_resolve(si, nm)
		target := p_mk(.Name, pos, cv_cell_id(nm) if cv_scopes[owner].cells[nm] else nm)
		value := p_mk(.Subscript, pos, p_mk(.Name, pos, cv_env_id()), cv_int(pos, i))
		append(out, node_add(Node{kind = .Assign, pos = pos, a = target, b = value}))
	}
	for nm in cv_sorted(sc.cells) {
		value: u32
		if sc.is_param[nm] {
			value = p_mk(.List_Display, pos, list_add([]u32{p_mk(.Name, pos, nm)}))
		} else {
			value = cv_call(pos, "__canopy_cell")
		}
		append(out, node_add(Node{kind = .Assign, pos = pos, a = p_mk(.Name, pos, cv_cell_id(nm)), b = value}))
	}
}

// The body of the def scope `si`: prologue, then the rewritten statements.
cv_rw_body :: proc(si: int, body: u32, pos: u32) -> u32 {
	saved := cv_si
	cv_si = si
	stmts := make([dynamic]u32, 0, 8, context.temp_allocator)
	cv_prologue(si, pos, &stmts)
	for s in list_get(body) {
		cv_rw_stmt(s, &stmts)
	}
	if len(stmts) == 0 {
		append(&stmts, p_mk(.Pass, pos))
	}
	cv_si = saved
	return list_add(stmts[:])
}

// A nested `def` (in the current scope): the node becomes the lifted module-level function; the result is the expression that makes the closure.
cv_lift :: proc(d: u32) -> u32 {
	c := cv_scope_of[d]
	csc := cv_scopes[c]
	nd := nodes[d]
	newparams, dflts := cv_lift_params(list_get(nd.b), nd.pos, true)
	lifted := intern(fmt.tprintf("__canopy_fn%d_%s", cv_counter, intern_get(nd.a)))
	cv_counter += 1
	call := cv_closure_call(nd.pos, p_mk(.Name, nd.pos, lifted), c, dflts[:], csc.qual)
	if gen_nested[nd.a] {
		gen_nested[lifted] = true
	}
	body := cv_rw_body(c, nd.c, nd.pos)
	nodes[d].a = lifted
	nodes[d].b = list_add(newparams[:])
	nodes[d].c = body
	append(&cv_lifted, d)
	return call
}

// One module-level `def` (or method): analyse it, and when it holds a nested function, a capturing lambda or a global / nonlocal
// declaration rewrite it. The lifted functions end up in cv_lifted.
cv_top_def :: proc(def: u32, cls: string) {
	nd := nodes[def]
	clear(&cv_scopes)
	clear(&cv_scope_of)
	cv_shadow = make([dynamic]u32, 0, 4, context.temp_allocator)
	cv_unknown = false
	cv_rewriting = false
	cv_any_dyn = false
	if cv_dyn_lambda == nil {
		cv_dyn_lambda = make(map[u32]bool)
	}
	clear(&cv_dyn_lambda)
	cv_top = 0
	qual := display_qual(nd.a, cls)
	if rtc_body_name(nd.a) {
		rtc_add_qualname(def, qual)
	}
	root := cv_build(-1, def, qual)
	cv_finish(root)
	involved := false
	if cv_any_dyn {
		involved = true
	}
	for sc in cv_scopes {
		if len(sc.free) > 0 || len(sc.glob) > 0 || len(sc.nonl) > 0 || len(sc.imp_copy) > 0 || (sc.parent >= 0 && !sc.is_lambda) {
			involved = true
		}
	}
	if !involved {
		return
	}
	if cv_unknown {
		fatal(cv_unknown_pos, "this construct is not supported inside a function that has a nested function, a closure or a global/nonlocal declaration")
	}
	cv_modes(root)
	cv_rewriting = true
	nodes[def].c = cv_rw_body(root, nd.c, nd.pos)
	cv_rewriting = false
}

closure_convert :: proc() {
	if cv_scope_of == nil {
		cv_scope_of = make(map[u32]int)
	}
	cv_lc_module()
	old := list_get(nodes[module_root].a)
	out := make([dynamic]u32, 0, len(old) + 8)
	for s in old {
		clear(&cv_lifted)
		#partial switch nodes[s].kind {
		case .Func_Def:
			cv_top_def(s, "")
		case .Class_Def:
			cname := intern_get(nodes[s].a)
			for m in list_get(nodes[s].b) {
				if nodes[m].kind == .Func_Def {
					cv_top_def(m, cname)
				} else if nodes[m].kind == .Pass {
					nodes[m].a = 0
				}
			}
		case .Pass:
			nodes[s].a = 0 // `global x` at module level does nothing
		}
		append(&out, ..cv_lifted[:])
		append(&out, s)
	}
	nodes[module_root].a = list_add(out[:])
}
