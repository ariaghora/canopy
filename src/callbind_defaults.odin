package main

import "core:fmt"
import "core:strings"

/*
Parameter defaults that are not constants (milestone 3, item 5): `def f(x: list[int] = [])`, `def f(n: int = compute())`,
`def f(hi=LIMIT)`, `lambda k=[]: k`.

CPython evaluates a default ONCE, when the `def` statement (or the lambda expression) executes, and every call that omits the argument
receives that very object. canopy gets the same behaviour with a hidden module-level variable:

  PARSER. A default that is not a constant (int / float / str / bool / None literal, optionally negated) is replaced by the Name
  `__canopy_dN`, and the parser inserts `__canopy_dN = <expr>` (`__canopy_dN: <annotation> = <expr>` when the parameter is annotated,
  so the variable has the declared type) before the statement that holds the def / lambda (`p_hoisted`, flushed by p_parse_statement;
  in a static class body, default assignments stay in the class body in source order and p_class_attrs rewrites class-body names and
  runs them in order with the class attribute assignments). So the expression runs at the point where the def would run, in source
  order with the other module or class-body statements, and its value is stored once. A lambda that is created inside a function body
  or a loop cannot have such a default (one record serves every evaluation of the expression, which could not give each lambda its own
  default object): the parser rejects it.

  CHECKER. `ck_default_type` accepts such a Name (it has no type of its own: the call site reads the variable). At every call that
  omits the argument the call-site copy of the default (callbind.odin) is an ordinary read of the hidden global, so unannotated
  parameters get the global's type in their instance key. `ck_resolve_defaults` binds the default Name nodes of the parameter lists
  that the emitter reads itself (rt_func records, thunks) to their global after the last round.

  EMITTER. A function value (rt_func record) needs its positional defaults boxed in the record: constants are stored in main before
  the module statements, the others when the def statement / lambda expression runs (`em_fill_name_defaults`). Methods fill them
  when the class statement runs, as for constants. A keyword-only default is read by the thunk when it is called.
*/

// Statements the parser must insert before the statement it is parsing (the hidden assignments of defaults).
@(thread_local) p_hoisted: [dynamic]u32
@(thread_local) p_hoist_count: int

// Lambdas with a hoisted (non-constant) default seen so far and the position of the last one: a comprehension rejects them
// (its element, conditions and later iterables run once per item), and so does a lambda body (p_in_lambda counts the nesting).
@(thread_local) p_lambda_hoists: int
@(thread_local) p_lambda_hoist_pos: u32
@(thread_local) p_in_lambda: int

name_is_hidden_default :: proc(id: u32) -> bool {
	text := intern_get(id)
	// in an imported module the name carries the module's prefix (ld_mangle): `__canopy_m3___canopy_d0`
	return strings.has_prefix(text, "__canopy_d") || (strings.has_prefix(text, "__canopy_m") && strings.contains(text, "___canopy_d"))
}

// The defaults that stay in place: an int / float / str / bool / None literal, optionally negated.
p_default_is_const :: proc(d: u32) -> bool {
	nd := nodes[d]
	#partial switch nd.kind {
	case .Int_Lit, .Str_Lit, .Bool_Lit, .None_Lit:
		return true
	case .Float_Lit:
		return .Imag_Lit not_in nd.flags
	case .Unary:
		inner := nodes[nd.a]
		return (nd.op == .Neg || nd.op == .Pos) && (inner.kind == .Int_Lit || (inner.kind == .Float_Lit && .Imag_Lit not_in inner.flags))
	}
	return false
}

// Moves the default expression `value` of a parameter (annotation node `annotation` or 0) into a hidden assignment that runs
// before the current statement; returns the Name node that replaces it.
p_hoist_default :: proc(is_lambda: bool, annotation: u32, value: u32, pos: u32) -> u32 {
	if is_lambda && p_in_func {
		// inside a function the default stays in the lambda expression: closures.odin turns the lambda into a closure whose
		// defaults are evaluated each time the expression runs, as in CPython
		return value
	}
	if is_lambda && (p_loops > 0 || p_in_lambda > 0) && !p_in_class {
		// in a loop, a comprehension or a lambda body the default stays in the lambda expression: closures_lift.odin turns the
		// lambda into a def and a closure whose defaults are evaluated each time the expression runs, as in CPython
		return value
	}
	if is_lambda && (p_in_func || p_loops > 0 || p_in_lambda > 0) {
		p_fail(pos, "a lambda that is created inside a function, a loop, a comprehension or another lambda cannot have a default value that is not a constant: CPython evaluates it each time the lambda expression runs, and canopy creates the lambda once")
	}
	if is_lambda {
		p_lambda_hoists += 1
		p_lambda_hoist_pos = pos
		p_lambda_hoist_what = 0
	}
	id := intern(fmt.tprintf("__canopy_d%d", p_hoist_count))
	p_hoist_count += 1
	stmt: u32
	if annotation != 0 {
		stmt = p_mk(.Ann_Assign, pos, p_mk(.Name, pos, id), ck_copy_node(annotation), value)
	} else {
		stmt = p_mk(.Assign, pos, p_mk(.Name, pos, id), value)
	}
	append(&p_hoisted, stmt)
	ref := p_mk(.Name, pos, id)
	if is_lambda {
		append(&p_lam_hoist_list, Lam_Hoist{ref = ref, value = value, stmt = stmt})
	}
	return ref
}

// One entry per count of p_lambda_hoists: the Name that replaced a lambda's default, the default and the hidden assignment (a generator
// expression hoist is an entry with ref 0).
Lam_Hoist :: struct {
	ref, value, stmt: u32,
}
@(thread_local) p_lam_hoist_list: [dynamic]Lam_Hoist

// A comprehension ends and lambdas created inside it (since the hoist count `from`) hoisted their defaults: the defaults go back into the
// lambda expressions, where closures_lift.odin evaluates them each time the expression runs, as CPython does for every item.
// Generator-expression defs hoisted inside the comprehension (e.ref == 0, outside the first iterable [iter0_start..iter0_end)) are pulled
// out of p_hoisted and returned so the enclosing comprehension lifts into a function that defines them in its own scope.
p_unhoist_lambdas :: proc(from: int, iter0_start: int, iter0_end: int) -> [dynamic]u32 {
	inner_defs := make([dynamic]u32, 0, 2, context.temp_allocator)
	if from >= len(p_lam_hoist_list) {
		return inner_defs
	}
	kept := make([dynamic]Lam_Hoist, 0, 2, context.temp_allocator)
	for e, off in p_lam_hoist_list[from:] {
		idx := from + off
		if iter0_start >= 0 && idx >= iter0_start && idx < iter0_end {
			append(&kept, e)
			continue
		}
		if e.ref != 0 {
			nodes[e.ref] = nodes[e.value]
		} else {
			append(&inner_defs, e.stmt)
		}
		for s, i in p_hoisted {
			if s == e.stmt {
				ordered_remove(&p_hoisted, i)
				break
			}
		}
	}
	resize(&p_lam_hoist_list, from)
	for k in kept {
		append(&p_lam_hoist_list, k)
	}
	p_lambda_hoists = len(p_lam_hoist_list)
	return inner_defs
}

// At the end of p_parse_statement: the hidden assignments made while parsing the statement go before it. Inside a static class body,
// hoisted Func_Def helpers (lambdas, generator expressions, staticmethod/classmethod bodies) bubble up before the class statement, while
// hidden default assignments stay in the class body in source order so p_class_attrs evaluates them in the class namespace.
// `outer` is what was pending when the statement began.
p_flush_hoists :: proc(out: ^[dynamic]u32, base: int, outer: [dynamic]u32) {
	mine := p_hoisted
	p_hoisted = outer
	if len(mine) == 0 {
		return
	}
	if p_in_class && p_depth == 1 {
		in_body := make([dynamic]u32, 0, len(mine), context.temp_allocator)
		for s in mine {
			if nodes[s].kind == .Func_Def {
				append(&p_hoisted, s)
			} else {
				append(&in_body, s)
			}
		}
		if len(in_body) > 0 {
			inject_at_elems(out, base, ..in_body[:])
		}
		return
	}
	emitted := make([dynamic]u32, 0, len(mine), context.temp_allocator)
	for s in mine {
		if nodes[s].kind == .Func_Def {
			p_emit_def(&emitted, s)
		} else {
			append(&emitted, s)
		}
	}
	inject_at_elems(out, base, ..emitted[:])
}

// After the last round: the default Name nodes of every parameter list the emitter reads itself get their global.
ck_resolve_defaults :: proc() {
	for inst in ck_insts {
		if inst.used {
			ck_resolve_param_defaults(inst.node)
		}
	}
	for m in cmethods {
		ck_resolve_param_defaults(m.node)
	}
}

ck_resolve_param_defaults :: proc(fnode: u32) {
	params := list_get(nodes[fnode].b)
	for i in 0 ..< len(params) / 3 {
		_, d := param_split(params[3 * i + 1])
		if d == 0 || nodes[d].kind != .Name || !name_is_hidden_default(nodes[d].a) {
			continue
		}
		sym, found := ck_glob_get(nodes[d].a)
		if !found {
			fatal(nodes[d].pos, "internal error: the default value of parameter '%s' was never evaluated", intern_get(params[3 * i]))
		}
		nodes[d].b = sym
		nodes[d].type = symbols[sym].type
		nodes[d].flags = {}
	}
}

// A function value's positional defaults that are not constants are boxed into its rt_func record when the def statement or the
// lambda expression runs.
em_fill_name_defaults :: proc(tm: Func_Template) {
	if !emf_needs_record(tm) {
		return
	}
	inst := ck_insts[tm.dyn_inst]
	params := list_get(nodes[inst.node].b)
	npos := param_npos(params)
	first := npos - emf_param_defaults(inst.node)
	for k in first ..< npos {
		_, def := param_split(params[3 * k + 1])
		if nodes[def].kind != .Name {
			continue
		}
		if nodes[def].b != 0 && nodes[def].b in em_dflt_links {
			continue
		}
		v := em_lower(def)
		em_ln(inst.cname, fmt.tprintf("__dflt[%d] = ", k - first), em_box(v, nodes[def].type), ";")
		em_emit_mod_dirty(split_tag_owner(inst.cname), fmt.tprintf("%s__dflt[%d]", inst.cname, k - first), TY_VALUE)
	}
}
