package main

import "core:fmt"

// ===========================================================================================================
// Generator expressions as values (F9). See docs/DESIGN.md "Generators".
//
// A generator expression that is the sole argument of sum / min / max / any / all / list / tuple / set / frozenset / sorted is fused into
// that call's loop (a Gen_Exp node, no generator object). Anywhere else (stored, returned, passed, iterated by a `for`, ...) the parser
// rewrites it into a call of a generator function that it defines just before the statement that holds the expression (p_hoisted):
//
//     (elt for a in X if c for b in Y)      ==>      def __genexpr_N(__ge_it):                    __genexpr_N(__canopy_iter(X))
//                                                        for a in __ge_it:
//                                                            if c:
//                                                                for b in Y:
//                                                                    yield elt
//
// X is evaluated where the expression is, as in CPython; the other clauses run when the generator runs. `range(...)` as the first iterable
// passes its arguments (the arguments of range are evaluated where the expression is, and no range object is made). The names of the
// expression are the locals of the generator function, and what the element and the conditions read from the enclosing scopes is a closure
// variable, so the ordinary closure conversion applies. The rewrite is refused in a class body, in a lambda and in a comprehension: the
// def would not see the names of that scope (recorded in docs/GAPS.md).
// ===========================================================================================================

@(thread_local) p_genexp_count: int
@(thread_local) p_fused_at: int // the token index of the first argument of the call of a fused consumer being parsed
@(thread_local) p_lambda_hoist_what: int // what the last hoist counted in p_lambda_hoists was: 0 the default of a lambda, 1 a generator expression

// Is `callee` the name of a builtin whose loop absorbs a generator expression argument?
p_is_fused_consumer :: proc(callee: u32) -> bool {
	if nodes[callee].kind != .Name {
		return false
	}
	switch intern_get(nodes[callee].a) {
	case "sum", "min", "max", "any", "all", "list", "tuple", "set", "frozenset", "sorted":
		return true
	}
	return false
}

// Check PEP 572 walrus restrictions for a comprehension/genexp that is lowered to a hoisted Func_Def:
// cannot rebind a comprehension iteration variable, and cannot use `:=` inside a comprehension in a class body.
p_check_comp_walrus :: proc(elt: u32, cl: []u32) {
	if !have_walrus {
		return
	}
	targets := make([dynamic]u32, 0, 4, context.temp_allocator)
	walrus_expr(elt, &targets)
	for c, k in cl {
		cf := nodes[c]
		if k > 0 {
			walrus_expr(cf.b, &targets)
		}
		for cond in list_get(cf.c) {
			walrus_expr(cond, &targets)
		}
	}
	if len(targets) == 0 {
		return
	}
	if p_in_class && !p_in_func && p_in_lambda == 0 {
		p_fail(nodes[targets[0]].pos, "assignment expression within a comprehension cannot be used in a class body")
	}
	for t in targets {
		tname := nodes[t].a
		for c in cl {
			if nodes[nodes[c].a].a == tname {
				p_failf(nodes[t].pos, "assignment expression cannot rebind comprehension iteration variable '%s'", intern_get(tname))
			}
		}
	}
}

// The generator expression (element, list ref of Comp_For clauses) as a call of a hoisted generator function.
p_genexp_value :: proc(pos: u32, elt: u32, clauses_ref: u32, pre_stmts: []u32 = nil, is_async := false) -> u32 {
	if p_in_class && !p_in_func && p_in_lambda == 0 {
		p_fail(pos, "a generator expression that is stored, returned or passed (and not the argument of sum, min, max, any, all, list, tuple, set, frozenset or sorted) is not supported in a class body yet")
	}
	cl := make([dynamic]u32, 0, 4, context.temp_allocator)
	append(&cl, ..list_get(clauses_ref))
	p_check_comp_walrus(elt, cl[:])
	id := p_genexp_count
	p_genexp_count += 1
	def_name := intern(fmt.tprintf("__genexpr_%d", id))

	// the first iterable: evaluated here and passed in
	first := nodes[cl[0]]
	params := make([dynamic]u32, 0, 9, context.temp_allocator)
	args := make([dynamic]u32, 0, 3, context.temp_allocator)
	first_iter: u32
	first_is_async := .Async_For in first.flags
	b0 := nodes[first.b]
	is_range := false
	if !first_is_async && b0.kind == .Call && nodes[b0.a].kind == .Name && intern_get(nodes[b0.a].a) == "range" && b0.c == 0 {
		rargs := list_get(b0.b)
		is_range = len(rargs) >= 1 && len(rargs) <= 3
		for r in rargs {
			if nodes[r].kind == .Starred {
				is_range = false
			}
		}
	}
	if first_is_async {
		pname := intern("__ge_ait")
		append(&params, pname, 0, 0)
		append(&args, cv_call(first.pos, "__canopy_aiter", first.b))
		first_iter = p_mk(.Name, first.pos, pname)
	} else if is_range {
		rargs := make([dynamic]u32, 0, 3, context.temp_allocator)
		append(&rargs, ..list_get(b0.b))
		inner := make([dynamic]u32, 0, 3, context.temp_allocator)
		for r, k in rargs {
			pname := intern(fmt.tprintf("__ge_%d", k))
			append(&params, pname, 0, 0)
			append(&args, r)
			append(&inner, p_mk(.Name, first.pos, pname))
		}
		first_iter = p_mk(.Call, first.pos, b0.a, list_add(inner[:]), 0)
	} else {
		pname := intern("__ge_it")
		append(&params, pname, 0, 0)
		append(&args, cv_call(first.pos, "__canopy_iter", first.b))
		first_iter = p_mk(.Name, first.pos, pname)
	}

	// the body, innermost first
	stmt := p_mk(.Expr_Stmt, pos, cv_call(pos, "__canopy_yield", elt))
	body := list_add([]u32{stmt})
	for k := len(cl) - 1; k >= 0; k -= 1 {
		c := nodes[cl[k]]
		conds := make([dynamic]u32, 0, 2, context.temp_allocator)
		append(&conds, ..list_get(c.c))
		for j := len(conds) - 1; j >= 0; j -= 1 {
			body = list_add([]u32{p_mk(.If, nodes[conds[j]].pos, conds[j], body, 0)})
		}
		it := c.b
		if k == 0 {
			it = first_iter
		}
		if .Async_For in c.flags {
			body = p_make_async_for_stmts(c.pos, c.a, it, body, k == 0)
		} else {
			body = list_add([]u32{node_add(Node{kind = .For, pos = c.pos, a = c.a, b = it, c = body})})
		}
	}
	if len(pre_stmts) > 0 {
		stmts := make([dynamic]u32, 0, len(pre_stmts) + 1, context.temp_allocator)
		append(&stmts, ..pre_stmts)
		append(&stmts, ..list_get(body))
		body = list_add(stmts[:])
	}
	flags: Node_Flags = {.Generator, .Comp_Scope}
	if is_async {
		flags += {.Coroutine, .Async_Gen, .Gen_Nested}
		gen_nested[def_name] = true
	}
	def := node_add(Node{kind = .Func_Def, pos = pos, a = def_name, b = list_add(params[:]), c = body, d = 0, flags = flags})
	append(&p_hoisted, def)
	p_lambda_hoists += 1
	p_lambda_hoist_pos = pos
	p_lambda_hoist_what = 1
	append(&p_lam_hoist_list, Lam_Hoist{stmt = def})
	return p_mk(.Call, pos, p_mk(.Name, pos, def_name), list_add(args[:]), 0)
}

// A list/set/dict comprehension whose body contains a hoisted generator expression: lift the comprehension into a helper function
// whose body starts with `pre_stmts`, so nested generator functions capture the comprehension's loop variables via closures.
p_comp_value :: proc(pos: u32, elt: u32, clauses_ref: u32, comp_kind: u32, pre_stmts: []u32, is_async := false) -> u32 {
	if p_in_class && !p_in_func && p_in_lambda == 0 {
		p_fail(pos, "a generator expression that is stored, returned or passed (and not the argument of sum, min, max, any, all, list, tuple, set, frozenset or sorted) is not supported in a class body yet")
	}
	cl := make([dynamic]u32, 0, 4, context.temp_allocator)
	append(&cl, ..list_get(clauses_ref))
	p_check_comp_walrus(elt, cl[:])
	id := p_genexp_count
	p_genexp_count += 1
	def_name := intern(fmt.tprintf("__comp_%d", id))

	first := nodes[cl[0]]
	params := make([dynamic]u32, 0, 9, context.temp_allocator)
	args := make([dynamic]u32, 0, 3, context.temp_allocator)
	first_iter: u32
	first_is_async := .Async_For in first.flags
	b0 := nodes[first.b]
	is_range := false
	if !first_is_async && b0.kind == .Call && nodes[b0.a].kind == .Name && intern_get(nodes[b0.a].a) == "range" && b0.c == 0 {
		rargs := list_get(b0.b)
		is_range = len(rargs) >= 1 && len(rargs) <= 3
		for r in rargs {
			if nodes[r].kind == .Starred {
				is_range = false
			}
		}
	}
	if first_is_async {
		pname := intern("__ge_ait")
		append(&params, pname, 0, 0)
		append(&args, cv_call(first.pos, "__canopy_aiter", first.b))
		first_iter = p_mk(.Name, first.pos, pname)
	} else if is_range {
		rargs := make([dynamic]u32, 0, 3, context.temp_allocator)
		append(&rargs, ..list_get(b0.b))
		inner := make([dynamic]u32, 0, 3, context.temp_allocator)
		for r, k in rargs {
			pname := intern(fmt.tprintf("__ge_%d", k))
			append(&params, pname, 0, 0)
			append(&args, r)
			append(&inner, p_mk(.Name, first.pos, pname))
		}
		first_iter = p_mk(.Call, first.pos, b0.a, list_add(inner[:]), 0)
	} else {
		pname := intern("__ge_it")
		append(&params, pname, 0, 0)
		append(&args, cv_call(first.pos, "__canopy_iter", first.b))
		first_iter = p_mk(.Name, first.pos, pname)
	}

	res_name := intern("__canopy_cr")
	init_val: u32
	body: u32
	switch comp_kind {
	case 1:
		init_val = cv_call(pos, "set")
		inner_stmt := node_add(Node{kind = .Aug_Assign, op = .Bit_Or, pos = pos, a = p_mk(.Name, pos, res_name), b = p_mk(.Set_Display, pos, list_add([]u32{elt}))})
		body = list_add([]u32{inner_stmt})
	case 2:
		init_val = p_mk(.Dict_Display, pos, 0)
		items := list_get(nodes[elt].a)
		// Evaluate key before value (PEP 572 / Python 3.8+ dict comprehension evaluation order).
		ck := p_hidden_id()
		cv := p_hidden_id()
		s1 := p_assign_node(pos, p_mk(.Name, pos, ck), items[0])
		s2 := p_assign_node(pos, p_mk(.Name, pos, cv), items[1])
		s3 := node_add(Node{kind = .Assign, pos = pos, a = p_mk(.Subscript, pos, p_mk(.Name, pos, res_name), p_mk(.Name, pos, ck)), b = p_mk(.Name, pos, cv)})
		body = list_add([]u32{s1, s2, s3})
	case:
		init_val = p_mk(.List_Display, pos, 0)
		inner_stmt := node_add(Node{kind = .Aug_Assign, op = .Add, pos = pos, a = p_mk(.Name, pos, res_name), b = p_mk(.List_Display, pos, list_add([]u32{elt}))})
		body = list_add([]u32{inner_stmt})
	}
	for k := len(cl) - 1; k >= 0; k -= 1 {
		c := nodes[cl[k]]
		conds := make([dynamic]u32, 0, 2, context.temp_allocator)
		append(&conds, ..list_get(c.c))
		for j := len(conds) - 1; j >= 0; j -= 1 {
			body = list_add([]u32{p_mk(.If, nodes[conds[j]].pos, conds[j], body, 0)})
		}
		it := c.b
		if k == 0 {
			it = first_iter
		}
		if .Async_For in c.flags {
			body = p_make_async_for_stmts(c.pos, c.a, it, body, k == 0)
		} else {
			body = list_add([]u32{node_add(Node{kind = .For, pos = c.pos, a = c.a, b = it, c = body})})
		}
	}
	stmts := make([dynamic]u32, 0, len(pre_stmts) + 3, context.temp_allocator)
	append(&stmts, ..pre_stmts)
	append(&stmts, node_add(Node{kind = .Assign, pos = pos, a = p_mk(.Name, pos, res_name), b = init_val}))
	append(&stmts, ..list_get(body))
	append(&stmts, p_mk(.Return, pos, p_mk(.Name, pos, res_name)))
	flags: Node_Flags = {.Comp_Scope}
	if is_async {
		flags += {.Generator, .Coroutine, .Gen_Nested}
		gen_nested[def_name] = true
	}
	def := node_add(Node{kind = .Func_Def, pos = pos, a = def_name, b = list_add(params[:]), c = list_add(stmts[:]), d = 0, flags = flags})
	append(&p_hoisted, def)
	p_lambda_hoists += 1
	p_lambda_hoist_pos = pos
	p_lambda_hoist_what = 1
	append(&p_lam_hoist_list, Lam_Hoist{stmt = def})
	call := p_mk(.Call, pos, p_mk(.Name, pos, def_name), list_add(args[:]), 0)
	if is_async {
		return cv_call(pos, "__canopy_await", call)
	}
	return call
}
