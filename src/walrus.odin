package main

import "core:strings"

// F11: assignment expressions `(name := value)`.
//
// The parser makes a Walrus node (a = the target Name node, b = the value expression) wherever CPython accepts a named
// expression without parentheses (the condition of `if`/`elif`/`while`, an `assert` test, a positional call argument,
// an element of a list display or a parenthesised group) and inside any pair of parentheses.
// The checker assigns like an assignment statement does (ck_assign) and the value of the expression is the variable
// after the store. The target of a walrus is a local of the function (found by ck_scan_locals) or a module variable.
// Not supported (compile errors): a walrus inside a comprehension (CPython binds the target in the enclosing scope),
// a walrus in a function that has a nested function, a closure or a global/nonlocal declaration (closures.odin), and a
// walrus in an imported module (modules_load.odin).

@(thread_local) have_walrus: bool // some `:=` was parsed: the checker keeps flow snapshots around the operands that may not run

p_walrus_desc :: proc(e: u32) -> string {
	#partial switch nodes[e].kind {
	case .Attribute:
		return "attribute"
	case .Subscript:
		return "subscript"
	case .Call:
		return "function call"
	case .Int_Lit, .Float_Lit, .Str_Lit:
		return "literal"
	case .Bool_Lit:
		return "True" if nodes[e].a != 0 else "False"
	case .None_Lit:
		return "None"
	case .Tuple_Display:
		return "tuple"
	case .List_Display:
		return "list"
	case .Dict_Display:
		return "dict literal"
	case .Set_Display:
		return "set display"
	case .Compare:
		return "comparison"
	case .If_Exp:
		return "conditional expression"
	case .Lambda:
		return "lambda"
	case .Gen_Exp:
		return "generator expression"
	case .List_Comp:
		if nodes[e].c == 1 {
			return "set comprehension"
		}
		if nodes[e].c == 2 {
			return "dict comprehension"
		}
		return "list comprehension"
	}
	return "expression"
}

// An expression, or `name := expression`. `item`: `*expression` is also accepted (displays and groups).
p_parse_named :: proc(item: bool) -> u32 {
	start := p_pos()
	if p_kind() == .Name && p_tok_kind(p_tok + 1) == .Op && p_tok_text(p_tok + 1) == ":=" {
		target := p_parse_atom()
		if nodes[target].kind != .Name {
			p_failf(start, "cannot use assignment expressions with %s", p_walrus_desc(target))
		}
		p_advance() // :=
		have_walrus = true
		value := p_parse_expr()
		return p_mk(.Walrus, start, target, value)
	}
	e := p_parse_item() if item else p_parse_expr()
	if p_is_op(":=") {
		p_failf(start, "cannot use assignment expressions with %s", p_walrus_desc(e))
	}
	return e
}

// Name nodes that are targets of assignment expressions in the expression n (the bodies of lambdas are other scopes).
walrus_expr :: proc(n: u32, out: ^[dynamic]u32) {
	if n == 0 {
		return
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Walrus:
		append(out, nd.a)
		walrus_expr(nd.b, out)
	case .Unary, .Attribute, .Starred:
		walrus_expr(nd.a, out)
	case .Binary, .Bool_Op, .Subscript:
		walrus_expr(nd.a, out)
		walrus_expr(nd.b, out)
	case .If_Exp, .Slice:
		walrus_expr(nd.a, out)
		walrus_expr(nd.b, out)
		walrus_expr(nd.c, out)
	case .Compare:
		walrus_expr(nd.a, out)
		ops := list_get(nd.b)
		for i := 1; i < len(ops); i += 2 {
			walrus_expr(ops[i], out)
		}
	case .Call:
		walrus_expr(nd.a, out)
		for arg in list_get(nd.b) {
			walrus_expr(arg, out)
		}
		kws := list_get(nd.c)
		for i := 1; i < len(kws); i += 2 {
			walrus_expr(kws[i], out)
		}
	case .List_Display, .Tuple_Display, .Set_Display, .Dict_Display:
		for e in list_get(nd.a) {
			walrus_expr(e, out)
		}
	case .List_Comp, .Gen_Exp:
		for clause in list_get(nd.b) {
			cf := nodes[clause]
			walrus_expr(cf.b, out)
			for cond in list_get(cf.c) {
				walrus_expr(cond, out)
			}
		}
		walrus_expr(nd.a, out)
	}
}

// The walrus targets in the expressions of statement s itself (not in the statements nested in it).
walrus_stmt :: proc(s: u32, out: ^[dynamic]u32) {
	nd := nodes[s]
	#partial switch nd.kind {
	case .Expr_Stmt, .Return, .If, .While:
		walrus_expr(nd.a, out)
	case .Assign:
		walrus_expr(nd.b, out)
		walrus_expr(nd.a, out)
		for t in list_get(nd.c) {
			walrus_expr(t, out)
		}
	case .Ann_Assign:
		walrus_expr(nd.c, out)
	case .Aug_Assign, .Assert, .Raise:
		walrus_expr(nd.a, out)
		walrus_expr(nd.b, out)
	case .For:
		walrus_expr(nd.b, out)
	case .Del:
		for t in list_get(nd.a) {
			walrus_expr(t, out)
		}
	case .Try:
		for h in list_get(nd.b) {
			walrus_expr(nodes[h].a, out)
		}
	}
}

// The checker side. A walrus target in a function is a local: declared up front with the others.
ck_scan_walrus :: proc(s: u32) {
	if !have_walrus {
		return
	}
	targets := make([dynamic]u32, 0, 4, context.temp_allocator)
	walrus_stmt(s, &targets)
	for t in targets {
		ck_declare_local(t, s)
	}
}

// In a loop body the names that a walrus assigns may be assigned when the body starts again.
ck_prescan_walrus :: proc(s: u32) {
	if !have_walrus {
		return
	}
	targets := make([dynamic]u32, 0, 4, context.temp_allocator)
	walrus_stmt(s, &targets)
	for t in targets {
		ck_may_name(t)
	}
}

ck_walrus :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	target := nodes[nd.a]
	if len(ck_comp_vars) != 0 {
		if ck_cbody_ns_sym != 0 {
			fatal(nd.pos, "assignment expression within a comprehension cannot be used in a class body")
		}
		for cv in ck_comp_vars {
			if cv[0] == target.a {
				fatal(nd.pos, "assignment expression cannot rebind comprehension iteration variable '%s'", intern_get(target.a))
			}
		}
	}
	if ck_is_dunder(target.a) {
		fatal(target.pos, "assignment expressions to the dunder name '%s' are not supported", intern_get(target.a))
	}
	if ck_cur_func != 0 {
		if _, found := ck_local_get(target.a); !found && .Global_Target not_in target.flags {
			fatal(nd.pos, "an assignment expression to '%s' is only supported in the body of a def, not here (a lambda, or a function with 'global' or 'nonlocal')", intern_get(target.a))
		}
	}
	vt := ck_expr(nd.b, false)
	ck_assign(nd.a, vt, true)
	sym := nodes[nd.a].b
	symbols[sym].walrus = true
	return nodes[nd.a].type
}

// The emitter side: store, then read the variable back into a temp (a later operand may rebind it).
em_walrus :: proc(n: Node) -> string {
	v := em_lower(n.b)
	em_store(n.a, v, nodes[n.b].type)
	if types[n.type].kind == .None {
		return em_name(nodes[n.a])
	}
	return em_temp(n.type, em_name(nodes[n.a]))
}

// A read of a variable that an assignment expression assigns: a copy, so that a walrus later in the same expression
// does not change the value that was read first (`x + (x := 5)`).
em_walrus_read :: proc(n: Node) -> string {
	name := em_name(n)
	if n.b != 0 && symbols[n.b].walrus && types[n.type].kind != .None && !strings.has_prefix(name, "(") {
		return em_temp(n.type, name)
	}
	return name
}

// An assignment expression met while an imported module is rewritten: not supported yet (the locals of a function of an
// imported module are collected from its statements, and its module-level names from its definitions).
rw_walrus :: proc(n: u32) {
	nd := nodes[n]
	rw_expr(nd.a)
	rw_expr(nd.b)
}
