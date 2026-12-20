package main

// enumerate / zip / reversed / sorted and the key= / default= keywords of min / max (milestone 3, item 2).
//
// enumerate, zip and reversed produce ITERATOR objects. Rule V2 (docs/DESIGN.md M2.14): an iterator object cannot be stored, printed or
// passed around, because canopy has no iterator value, so these three calls are accepted only where an iterable is consumed:
// the iterable of a `for` loop or of a comprehension clause, the argument of list() tuple() sum() min() max() sorted(), and as an
// argument of enumerate() / zip() (reversed() takes a sequence). Anywhere else they are a compile error (ck_builtin_call).
// The checker marks such a Call node with `builtin` = Enumerate / Zip / Reversed and type TY_INVALID (like a range call); its
// elements are Values (tuples for enumerate and zip). The emitter builds a runtime rt_iter (emi_source) and drives it with
// rt_iter_next, so a `for` over enumerate(xs) / zip(a, b) / reversed(xs) is live over a list that the body appends to, like CPython.
// sorted() is an ordinary call returning a List. min / max with keywords have type Value.

import "core:fmt"
import "core:strings"

// Builtin functions that may be passed as `key=`: the runtime provides a function value for each (rt_key_builtin).
CK_KEY_BUILTINS := [?]string{"len", "abs", "str", "repr", "bool"}

// Is `n` a call of enumerate / zip / reversed (decided by the callee name: the names cannot be rebound)?
ck_is_iter_call :: proc(n: u32) -> bool {
	nd := nodes[n]
	if nd.kind != .Call || nodes[nd.a].kind != .Name {
		return false
	}
	b, ok := ck_new_builtins[nodes[nd.a].a]
	if ok && b == .Zip && ck_call_is_ex(nd) {
		return false
	}
	return ok && (b == .Enumerate || b == .Zip || b == .Reversed)
}

// The keyword arguments of a call matched against the allowed names: result[k] is the value node of allowed[k], 0 when absent.
ck_kw_collect :: proc(nd: Node, name: string, allowed: []string) -> [2]u32 {
	found: [2]u32
	kws := list_get(nd.c)
	for i := 0; i + 1 < len(kws); i += 2 {
		text := intern_get(kws[i])
		slot := -1
		for a, k in allowed {
			if a == text {
				slot = k
			}
		}
		if slot < 0 {
			fatal(nodes[kws[i + 1]].pos, "%s() got an unexpected keyword argument '%s'", name, text)
		}
		if found[slot] != 0 {
			fatal(nodes[kws[i + 1]].pos, "keyword argument repeated: %s", text)
		}
		found[slot] = kws[i + 1]
	}
	return found
}

// The name when the key argument is a builtin function the runtime can pass as a function value, else "".
ck_key_builtin :: proc(n: u32) -> string {
	if nodes[n].kind == .Name {
		text := intern_get(nodes[n].a)
		for b in CK_KEY_BUILTINS {
			if b == text {
				return b
			}
		}
	}
	return ""
}

// The `key=` argument of sorted / min / max: any expression (a function value is called at run time; None means no key), or one of
// the builtins above by name.
ck_key_arg :: proc(n: u32) {
	if ck_key_builtin(n) != "" {
		nodes[n].type = TY_VALUE
		return
	}
	ck_expr(n, false)
}

// The start node of enumerate(iterable, start) / enumerate(iterable, start=...), 0 when absent.
iter_enum_start :: proc(call: Node) -> u32 {
	args := list_get(call.b)
	if len(args) > 1 {
		return args[1]
	}
	kws := list_get(call.c)
	for i := 0; i + 1 < len(kws); i += 2 {
		if intern_get(kws[i]) == "start" {
			return kws[i + 1]
		}
	}
	return 0
}

// The strict= node of zip(...), 0 when absent.
iter_zip_strict :: proc(call: Node) -> u32 {
	kws := list_get(call.c)
	for i := 0; i + 1 < len(kws); i += 2 {
		if intern_get(kws[i]) == "strict" {
			return kws[i + 1]
		}
	}
	return 0
}

// Check an enumerate / zip / reversed call that is used as an iterable.
ck_iter_call :: proc(it: u32) {
	call := nodes[it]
	b := ck_new_builtins[nodes[call.a].a]
	name := intern_get(nodes[call.a].a)
	nodes[call.a].b, _ = ck_glob_get(nodes[call.a].a)
	nodes[it].builtin = b
	nodes[it].type = TY_INVALID
	args := list_get(call.b)
	#partial switch b {
	case .Enumerate:
		kw := ck_kw_collect(call, name, []string{"start"})
		if len(args) < 1 {
			fatal(call.pos, "enumerate() missing required argument 'iterable' (pos 1)")
		}
		if len(args) > 2 {
			fatal(call.pos, "enumerate() takes at most 2 arguments (%d given)", len(args))
		}
		if len(args) == 2 && kw[0] != 0 {
			fatal(call.pos, "argument for enumerate() given by name ('start') and position (2)")
		}
		ck_iterable(args[0], false, name)
		start := iter_enum_start(call)
		if start != 0 {
			st := ck_expr_keep_pending(start)
			if st != TY_INVALID && st != TY_VALUE && !ck_is_index(st) {
				ck_terr(nodes[start].pos, "'%s' object cannot be interpreted as an integer", ck_pyname(st))
			}
		}
	case .Zip:
		kw := ck_kw_collect(call, name, []string{"strict"})
		// the first argument that is not iterable is the error; the later arguments are still evaluated, and the error must not
		// attach to one of their nodes (it belongs to the statement or expression that holds the zip)
		first: Ck_Rt_Error
		have_first := false
		for a in args {
			ck_iterable(a, false, name)
			if ck_has_pending {
				if !have_first {
					first, have_first = ck_pending, true
				}
				ck_has_pending = false
			}
		}
		if kw[0] != 0 {
			ck_expr(kw[0], false)
		}
		if have_first {
			ck_pending, ck_has_pending = first, true
		}
	case .Reversed:
		if call.c != 0 {
			fatal(call.pos, "reversed() takes no keyword arguments")
		}
		if len(args) != 1 {
			fatal(call.pos, "reversed expected 1 argument, got %d", len(args))
		}
		a := args[0]
		if ck_is_iter_call(a) {
			fatal(nodes[a].pos, "'%s' object is not reversible", intern_get(nodes[nodes[a].a].a))
		}
		if ck_is_range_call(a) {
			ck_range_call(a)
			return
		}
		t := ck_expr_view(a, true)
		#partial switch types[t].kind {
		case .Invalid, .Str, .List, .Tuple, .Dict, .Value:
		case:
			ck_terr(nodes[a].pos, "'%s' object is not reversible", ck_pyname(t))
		}
	}
}

// sorted(iterable, key=None, reverse=False) -> List
ck_sorted :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	args := list_get(nd.b)
	if len(args) != 1 {
		fatal(nd.pos, "sorted expected 1 argument, got %d", len(args))
	}
	kw := ck_kw_collect(nd, "sorted", []string{"key", "reverse"})
	ck_iterable(args[0], true, "sorted")
	if kw[0] != 0 {
		ck_key_arg(kw[0])
	}
	if kw[1] != 0 {
		ck_expr(kw[1], false)
	}
	return TY_LIST
}

// min / max with keyword arguments (key=, and default= for the one-iterable form) -> Value
ck_minmax_key :: proc(n: u32, name: string) -> Type_Id {
	nd := nodes[n]
	args := list_get(nd.b)
	kw := ck_kw_collect(nd, name, []string{"key", "default"})
	if len(args) == 0 {
		fatal(nd.pos, "%s expected at least 1 argument, got 0", name)
	}
	if len(args) == 1 {
		ck_iterable(args[0], true, name)
		if nodes[args[0]].kind == .Gen_Exp {
			ck_gen_key_default(name, kw)
		}
	} else {
		if kw[1] != 0 {
			fatal(nodes[kw[1]].pos, "Cannot specify a default for %s() with multiple positional arguments", name)
		}
		for a in args {
			ck_expr(a, false)
		}
	}
	if kw[0] != 0 {
		ck_key_arg(kw[0])
	}
	if kw[1] != 0 {
		ck_expr(kw[1], false)
	}
	return TY_VALUE
}

// ---------------------------------------------------------------------------
// Emitter
// ---------------------------------------------------------------------------

emi_is_iter :: proc(i: u32) -> bool {
	n := nodes[i]
	return n.kind == .Call && (n.builtin == .Enumerate || n.builtin == .Zip || n.builtin == .Reversed)
}

// An iterable node as a C `rt_iter` temp: a range call, an enumerate / zip / reversed call, or any other iterable expression.
emi_source :: proc(i: u32) -> string {
	n := nodes[i]
	if n.kind == .Call && n.builtin == .Range {
		start, stop, step := em_range_args(n)
		return em_temp_c("rt_iter", fmt.tprintf("rt_range_iterp(%s, %s, %s)", start, stop, step))
	}
	if emi_is_iter(i) {
		args := list_get(n.b)
		#partial switch n.builtin {
		case .Enumerate:
			sub := emi_source(args[0])
			start := "rt_pi(0)"
			if sn := iter_enum_start(n); sn != 0 {
				if st := nodes[sn].type; types[st].kind == .Int || types[st].kind == .Bool {
					start = em_as_int(em_lower(sn), st)
				} else {
					start = em_unbox(em_lower(sn), TY_INT)
				}
			}
			return em_temp_c("rt_iter", fmt.tprintf("rt_iter_enumerate(%s, %s)", sub, start))
		case .Zip:
			subs := make([]string, len(args), context.temp_allocator)
			for a, k in args {
				subs[k] = emi_source(a)
			}
			strict := "false"
			if sn := iter_zip_strict(n); sn != 0 {
				strict = em_truth(em_lower(sn), nodes[sn].type)
			}
			if len(args) == 0 {
				return em_temp_c("rt_iter", fmt.tprintf("rt_iter_zip(0, NULL, %s)", strict))
			}
			em_tmp += 1
			arr := fmt.tprintf("t%d", em_tmp)
			em_ln("rt_iter ", arr, fmt.tprintf("[%d]", len(args)), " = { ", strings.join(subs, ", ", context.temp_allocator), " };")
			return em_temp_c("rt_iter", fmt.tprintf("rt_iter_zip(%d, %s, %s)", len(args), arr, strict))
		case .Reversed:
			a := nodes[args[0]]
			if a.kind == .Call && a.builtin == .Range {
				start, stop, step := em_range_args(a)
				return em_temp_c("rt_iter", fmt.tprintf("rt_iter_reversed_rangep(%s, %s, %s)", start, stop, step))
			}
			v := em_lower(args[0])
			return em_temp_c("rt_iter", fmt.tprintf("rt_iter_reversed(%s)", em_box(v, a.type)))
		}
	}
	v := em_lower(i)
	return em_temp_c("rt_iter", fmt.tprintf("rt_val_iter(%s)", em_box(v, n.type)))
}

// Open a loop over an enumerate / zip / reversed call (the caller emits the body and then em_loop_close).
// Evaluate the operands of an enumerate / zip / reversed call whose consumer is an ill-typed operation (see emf_operands): the
// iterator itself is never built.
emi_discard_iter :: proc(i: u32) {
	n := nodes[i]
	for a in list_get(n.b) {
		if emi_is_iter(a) {
			emi_discard_iter(a)
		} else if !(nodes[a].kind == .Call && nodes[a].builtin == .Range) {
			emf_discard(em_lower(a))
		}
	}
	kws := list_get(n.c)
	for k := 1; k < len(kws); k += 2 {
		emf_discard(em_lower(kws[k]))
	}
}

// Open a loop over an enumerate / zip / reversed call (the caller emits the body and then em_loop_close).
emi_loop_open :: proc(it: u32) -> Em_Loop {
	iter := emi_source(it)
	em_tmp += 1
	cur := fmt.tprintf("t%d", em_tmp)
	em_ln("rt_val ", cur, " = rt_val_none();")
	em_ln("while (rt_iter_next(&", iter, ", &", cur, ")) {")
	em_ind += 1
	return Em_Loop{cur, TY_VALUE}
}
// `for i, x in enumerate(xs)` / `for a, b in zip(p, q)`: the parser gives the loop a hidden target `h` and the first body statement
// `u = __canopy_unpack(h, n, -1)`. When n is exactly what the iterator yields (2 for enumerate, the argument count for zip) no tuple and
// no unpack list need exist: the iterator writes the parts into ONE list that every step reuses, and the body copies the items out
// through `u` (only the parser's own unpack statements read the hidden names). Returns false when the loop has another shape.
emi_for_unpacked :: proc(n: Node) -> bool {
	it := nodes[n.b]
	if it.kind != .Call || (it.builtin != .Enumerate && it.builtin != .Zip) {
		return false
	}
	arity := 2 if it.builtin == .Enumerate else len(list_get(it.b))
	body := list_get(n.c)
	target := nodes[n.a]
	if arity == 0 || len(body) == 0 || target.kind != .Name || !strings.has_prefix(intern_get(target.a), "__canopy_u") {
		return false
	}
	first := nodes[body[0]]
	if first.kind != .Assign || first.c != 0 || nodes[first.a].kind != .Name || emf_flagged(body[0]) {
		return false
	}
	call := nodes[first.b]
	if call.kind != .Call || call.builtin != .Unpack {
		return false
	}
	args := list_get(call.b)
	if len(args) != 3 || nodes[args[0]].kind != .Name || nodes[args[0]].a != target.a {
		return false
	}
	if nodes[args[1]].kind != .Int_Lit || node_i64(nodes[args[1]]) != i64(arity) {
		return false
	}
	if nodes[args[2]].kind != .Int_Lit || node_i64(nodes[args[2]]) != -1 {
		return false
	}
	iter := emi_source(n.b)
	em_tmp += 1
	buf := fmt.tprintf("t%d", em_tmp)
	em_ln("rt_list *", buf, " = rt_list_new_cap(", fmt.tprintf("%d", arity), ");")
	for _ in 0 ..< arity {
		em_ln("rt_list_append(", buf, ", rt_val_none());")
	}
	em_ln("while (rt_iter_next_n(&", iter, ", ", buf, "->u.v)) {")
	em_ind += 1
	em_store_target(first.a, buf, TY_LIST)
	for s in body[1:] {
		em_stmt(s)
	}
	em_loop_close()
	return true
}

// A key= argument as a Value atom.
emi_key :: proc(n: u32) -> string {
	if b := ck_key_builtin(n); b != "" {
		return em_temp(TY_VALUE, fmt.tprintf("rt_key_builtin(\"%s\")", b))
	}
	return em_box(em_lower(n), nodes[n].type)
}

emi_sorted :: proc(n: Node) -> string {
	args := list_get(n.b)
	it := em_iterable_arg(args[0])
	key := "rt_val_none()"
	rev := "false"
	kws := list_get(n.c)
	for i := 0; i + 1 < len(kws); i += 2 {
		switch intern_get(kws[i]) {
		case "key":
			key = emi_key(kws[i + 1])
		case "reverse":
			rev = em_truth(em_lower(kws[i + 1]), nodes[kws[i + 1]].type)
		}
	}
	return em_temp(TY_LIST, fmt.tprintf("rt_val_as_list(rt_sorted(%s, %s, %s))", it, key, rev))
}

emi_minmax_key :: proc(n: Node) -> string {
	args := list_get(n.b)
	is_max := "true" if n.builtin == .Max else "false"
	it := ""
	arr := "NULL"
	if len(args) == 1 {
		it = em_iterable_arg(args[0])
	} else {
		arr = em_array(em_elements(args))
	}
	key := "rt_val_none()"
	has_default := "false"
	dflt := "rt_val_none()"
	kws := list_get(n.c)
	for i := 0; i + 1 < len(kws); i += 2 {
		switch intern_get(kws[i]) {
		case "key":
			key = emi_key(kws[i + 1])
		case "default":
			has_default = "true"
			dflt = em_box(em_lower(kws[i + 1]), nodes[kws[i + 1]].type)
		}
	}
	call := ""
	if len(args) == 1 {
		call = fmt.tprintf("rt_minmax_key(%s, %s, %s, %s, %s)", it, key, is_max, has_default, dflt)
	} else {
		call = fmt.tprintf("rt_minmax_args_key(%d, %s, %s, %s)", len(args), arr, key, is_max)
	}
	r := em_temp(TY_VALUE, call)
	return em_coerce_atom(r, TY_VALUE, n.type, n.pos)
}
