package main

import "core:strings"

/*
Identity of Values: `a is b` where an operand has the static type Value (or Num, or a plain int / float / str / tuple).

CPython answers `a is b` for an int, float, str or tuple by how the object was built (`int('1000') is int('1000')` is False, the same
object read twice is True), and canopy holds those by value, so it cannot match that. For everything else (instances, classes,
functions, lists, dicts, sets, bound methods, bool, None) the runtime compares allocations and the answer is CPython's. Two operands
can only be the same object when both may hold such a caching-sensitive value, so `a is b` is refused (at the end of `check()`) only
when BOTH operands may hold an int, float, str or tuple. An operand that cannot (a variable that only ever holds instances, a list
element of a list of instances, an instance field that only holds instances, ...) makes the answer exact: an object is never the
same object as an int, and two objects are compared by identity.

The analysis is whole-program, flow-insensitive and sound by construction: every location starts at "holds nothing caching-sensitive"
and grows by what is stored into it; anything it does not understand is "may hold one" (ID_PRIM). An abstract value has five bits:
ID_S: the value itself may be an int, float, str or tuple; ID_E1..ID_E4: nested elements (list, dict, set items) up to depth 4 may be
one (saturating at ID_E4). Locations: every variable symbol (assignments, for / comprehension targets, parameters), every parameter (the
arguments of every call that can reach it, the defaults), every return (per function), every attribute name (all stores to
`o.name`, class bodies, setattr with a constant name), and one global value for everything stored into a container by a
mutation (`xs.append(v)`, `d[k] = v`, any method call argument, `setattr` with a computed name). A function that is used as a
value, a method that is read as an attribute without being called, a class that is used as a value, `getattr` and `globals()` let
arguments arrive from callers the analysis cannot see: those parameters hold anything. Special methods (`__add__`, `__eq__`, ...) are
called by the runtime, so their parameters hold anything too.
*/

ID_S    :: u8(1)
ID_E1   :: u8(2)
ID_E2   :: u8(4)
ID_E3   :: u8(8)
ID_E4   :: u8(16)
ID_PRIM :: u8(31)

// One `a is b` / `a is not b` link that the static types alone did not decide; ck_identity_resolve decides it once the analysis has run.
Ck_Identity :: struct {
	left:  u32,
	right: u32,
	lt:    Type_Id,
	rt:    Type_Id,
}

ck_identity_pending: [dynamic]Ck_Identity

id_sym_av:    []u8
id_field_av:  map[u32]u8
id_known:     map[u32]bool
id_ret_av:    map[u32]u8
id_top:       map[u32]u8 // Func_Def node -> 1: its parameters after the receiver hold anything, 2: all of them
id_top_name:  map[u32]u8 // method name -> the same levels for every method of that name
id_special:   map[u32]bool
id_is_method: map[u32]bool
id_g:         u8
id_attr_any:  u8
id_glob_any:  u8
id_user_seq:  bool
id_all_top:   bool
id_all_meth:  bool
id_init_top:  bool
id_changed:   bool
id_ret_pairs: [dynamic][2]u32

// Attributes of the exception objects the runtime builds: a name from this list may be read from a builtin object, not only from a user class.
ID_EXC_ATTRS := [?]string {
	"args", "errno", "strerror", "filename", "filename2", "characters_written", "winerror", "value", "code", "msg", "name", "path", "obj",
	"start", "end", "reason", "encoding", "object", "lineno", "offset", "text", "exceptions", "real", "imag", "numerator", "denominator",
}

id_methods :: proc() -> []Class_Method {
	if len(cmethods) <= 1 {
		return nil
	}
	return cmethods[1:]
}

// An abstract list / set / dict holding elements `e`: every level moves one deeper (ID_E4 is "this deep or deeper").
id_container :: proc(e: u8) -> u8 {
	return (e << 1) & ID_PRIM | e & ID_E4
}

// The elements of `a` (an item read by subscript, an iteration variable): what the container holds one level up, plus what any mutation stored.
id_elem :: proc(a: u8) -> u8 {
	if a & ID_S != 0 || id_user_seq {
		return ID_PRIM
	}
	return (a >> 1) | a & ID_E4 | id_g
}

// `a` with what mutations stored into any container (a slice or a copy shares the elements).
id_with_g :: proc(a: u8) -> u8 {
	return a | id_container(id_g)
}

id_or_sym :: proc(s: u32, v: u8) {
	if s == 0 || int(s) >= len(id_sym_av) || v == 0 {
		return
	}
	if id_sym_av[s] | v != id_sym_av[s] {
		id_sym_av[s] |= v
		id_changed = true
	}
}

id_or_field :: proc(name: u32, v: u8) {
	if !id_known[name] {
		id_known[name] = true
		id_changed = true
	}
	old := id_field_av[name]
	if old | v != old {
		id_field_av[name] = old | v
		id_changed = true
	}
}

id_or_g :: proc(v: u8) {
	if id_g | v != id_g {
		id_g |= v
		id_changed = true
	}
}

id_builtin_method :: proc(name: u32) -> bool {
	text := intern_get(name)
	switch text {
	case "append", "keys", "values", "items", "upper", "lower":
		return true
	}
	for known in CK_PY_METHOD_NAMES {
		if known == text {
			return true
		}
	}
	return false
}

// What reading the attribute `name` may give (d = Attribute.d, how the checker reached it).
id_attr_av :: proc(name: u32, d: u32) -> u8 {
	text := intern_get(name)
	if text == "__class__" {
		return 0
	}
	if strings.has_prefix(text, "__") || d == ATTR_MODULE_CONST || d == ATTR_SYS_ARGV || !id_known[name] {
		return ID_PRIM
	}
	for known in ID_EXC_ATTRS {
		if known == text {
			return ID_PRIM
		}
	}
	return id_field_av[name] | id_attr_any
}

id_av_name :: proc(nd: Node) -> u8 {
	s := nd.b
	if s == 0 || int(s) >= len(symbols) {
		return ID_PRIM
	}
	#partial switch symbols[s].kind {
	case .Builtin, .Func, .Class, .Method:
		return 0
	case .Global:
		return id_sym_av[s] | id_glob_any
	case .Local, .Param, .Comp_Var:
		return id_sym_av[s]
	}
	return ID_PRIM
}

id_av_subscript :: proc(nd: Node) -> u8 {
	if nd.c == GLOBALS_ACCESS {
		return ID_PRIM
	}
	obj := id_av(nd.a)
	if id_user_seq {
		return ID_PRIM
	}
	if nodes[nd.b].kind == .Slice {
		return id_with_g(obj)
	}
	return id_elem(obj)
}

id_av_display :: proc(nd: Node) -> u8 {
	e := u8(0)
	words := list_get(nd.a)
	for w, i in words {
		if nd.kind == .Dict_Display && i % 2 == 1 && is_dict_unpack_key(words[i - 1]) {
			e |= id_elem(id_av(w)) // `**m`: what m holds ends up in the display
		} else {
			e |= id_av(w)
		}
	}
	r := id_container(e)
	if nd.kind == .Tuple_Display && nd.a != 0 {
		r |= ID_S
	}
	return r
}

id_av_comp :: proc(nd: Node) -> u8 {
	e := u8(0)
	if nd.kind == .List_Comp && nd.c == 2 && nodes[nd.a].kind == .Tuple_Display {
		for w in list_get(nodes[nd.a].a) {
			e |= id_av(w)
		}
	} else {
		e = id_av(nd.a)
	}
	return id_container(e)
}

// A method call `recv.name(args)`: the returns of the user methods of that name, plus what a builtin method of that name may give.
id_av_method :: proc(callee: Node, nd: Node) -> u8 {
	name := callee.b
	r := u8(0)
	for m in id_methods() {
		if m.name == name {
			r |= id_ret_av[m.node]
		}
	}
	rt := nodes[callee.a].type
	if rt != TY_INVALID && types[rt].kind == .Instance {
		return r
	}
	if !id_builtin_method(name) {
		return r
	}
	switch intern_get(name) {
	case "pop", "popleft", "get", "setdefault", "copy":
		recv := id_av(callee.a)
		if recv & ID_S != 0 {
			return ID_PRIM
		}
		r |= recv | id_elem(recv)
		for a in list_get(nd.b) {
			r |= id_av(a)
		}
		return r
	}
	return ID_PRIM
}

id_av_call :: proc(nd: Node) -> u8 {
	args := list_get(nd.b)
	if nd.builtin != .None {
		#partial switch nd.builtin {
		case .List, .Sorted, .Set, .Frozenset:
			if len(args) == 0 {
				return 0
			}
			return id_container(id_elem(id_av(args[0])))
		case .Type, .Exc_Class, .Cur_Exc, .Not_Implemented, .Globals:
			return 0
		case .Cell_Get:
			// the read of a cell that holds a class created by a class statement at run time (never an int, float, str or tuple)
			if len(args) == 2 && nodes[args[1]].kind == .Str_Lit {
				label := intern_get(nodes[args[1]].a)
				if len(label) > 1 && (strings.has_prefix(label[1:], "__canopy_cls") || rtc_targets[intern(label[1:])]) {
					return 0
				}
			}
		case .Getattr:
			if len(args) >= 2 && nodes[args[1]].kind == .Str_Lit {
				r := id_attr_av(nodes[args[1]].a, 0)
				if len(args) == 3 {
					r |= id_av(args[2])
				}
				return r
			}
		case .Dict:
			if len(args) == 0 && nd.c == 0 {
				return 0
			}
		}
		return ID_PRIM
	}
	callee := nodes[nd.a]
	#partial switch callee.kind {
	case .Name:
		s := callee.b
		if rtc_targets[callee.a] {
			return 0 // a class statement of the program made this name: its call gives an instance (a metaclass __call__ gives one too in any real program)
		}
		if s != 0 && int(s) < len(symbols) {
			#partial switch symbols[s].kind {
			case .Func:
				return id_ret_av[symbols[s].node]
			case .Class:
				return 0
			case .Builtin:
				if symbols[s].builtin == .Exc_Class {
					return 0
				}
			}
		}
	case .Attribute:
		return id_av_method(callee, nd)
	case .Subscript:
		if nodes[callee.a].kind == .Name && strings.has_prefix(intern_get(nodes[callee.a].a), "__canopy_prep") {
			return 0
		}
	}
	return ID_PRIM
}

// May the value of expression `n` be an int, float, str or tuple (ID_S), may its elements be (ID_E1), may something deeper be (ID_E2)?
id_av :: proc(n: u32) -> u8 {
	if n == 0 {
		return 0
	}
	nd := nodes[n]
	if nd.type != TY_INVALID {
		#partial switch types[nd.type].kind {
		case .Int, .Float, .Str, .Num, .Tuple:
			return ID_PRIM
		case .None, .Bool, .Func, .Instance, .Class_Obj, .Type_Obj:
			return 0
		}
	}
	#partial switch nd.kind {
	case .Int_Lit, .Float_Lit, .Str_Lit:
		return ID_PRIM
	case .Bool_Lit, .None_Lit, .Ellipsis_Lit, .Lambda:
		return 0
	case .Name:
		return id_av_name(nd)
	case .Subscript:
		return id_av_subscript(nd)
	case .Attribute:
		return id_attr_av(nd.b, nd.d)
	case .Call:
		return id_av_call(nd)
	case .List_Display, .Set_Display, .Dict_Display, .Tuple_Display:
		return id_av_display(nd)
	case .List_Comp, .Gen_Exp:
		return id_av_comp(nd)
	}
	return ID_PRIM
}

// The element an iteration over node `it` gives.
id_elem_of :: proc(it: u32) -> u8 {
	return id_elem(id_av(it))
}

id_taint_names :: proc(t: u32) {
	if t == 0 {
		return
	}
	tn := nodes[t]
	#partial switch tn.kind {
	case .Name:
		id_or_sym(tn.b, ID_PRIM)
	case .Tuple_Display, .List_Display:
		for w in list_get(tn.a) {
			id_taint_names(w)
		}
	case .Starred:
		id_taint_names(tn.a)
	}
}

// Store value `v` into the assignment target node `t`.
id_store_target :: proc(t: u32, v: u8) {
	tn := nodes[t]
	#partial switch tn.kind {
	case .Name:
		id_or_sym(tn.b, v)
	case .Attribute:
		id_or_field(tn.b, v)
	case .Subscript:
		if tn.c == GLOBALS_ACCESS {
			if id_glob_any | v != id_glob_any {
				id_glob_any |= v
				id_changed = true
			}
		} else {
			if nodes[tn.b].kind == .Slice {
				id_or_g(id_elem(v)) // the items of the assigned sequence become items of the list
				return
			}
			st := nodes[tn.a].type
			if st != TY_INVALID && types[st].kind == .List {
				id_or_g(v)
			} else {
				id_or_g(v | id_av(tn.b))
			}
		}
	case:
		id_taint_names(t)
	}
}

// The arguments of a call reach the parameters of function `fdef` (off = 1 skips a method's receiver).
id_bind :: proc(fdef: u32, args: []u32, kws: []u32, off: int) {
	if fdef == 0 {
		return
	}
	params := list_get(nodes[fdef].b)
	np := len(params) / 3
	for a, i in args {
		idx := i + off
		if idx >= np {
			break
		}
		id_or_sym(params[idx * 3 + 2], id_av(a))
	}
	for k := 0; k + 1 < len(kws); k += 2 {
		for p := off; p < np; p += 1 {
			if params[p * 3] == kws[k] {
				id_or_sym(params[p * 3 + 2], id_av(kws[k + 1]))
			}
		}
	}
}

id_call_effects :: proc(cn: Node) {
	args := list_get(cn.b)
	kws := list_get(cn.c)
	if cn.builtin != .None {
		if cn.builtin == .Setattr && len(args) == 3 {
			if nodes[args[1]].kind == .Str_Lit {
				id_or_field(nodes[args[1]].a, id_av(args[2]))
			} else {
				v := id_av(args[2])
				if id_attr_any | v != id_attr_any {
					id_attr_any |= v
					id_changed = true
				}
			}
		}
		return
	}
	callee := nodes[cn.a]
	#partial switch callee.kind {
	case .Name:
		s := callee.b
		if s == 0 || int(s) >= len(symbols) {
			return
		}
		#partial switch symbols[s].kind {
		case .Func:
			id_bind(symbols[s].node, args, kws, 0)
		case .Class:
			init_name := intern("__init__")
			for m in id_methods() {
				if m.name == init_name {
					id_bind(m.node, args, kws, 1)
				}
			}
		}
	case .Attribute:
		for m in id_methods() {
			if m.name == callee.b {
				id_bind(m.node, args, kws, 1)
			}
		}
		// any method may store its arguments in its receiver
		for a in args {
			id_or_g(id_av(a))
		}
		for k := 1; k < len(kws); k += 2 {
			id_or_g(id_av(kws[k]))
		}
	}
}

id_mark_top :: proc(fdef: u32, level: u8) {
	if id_top[fdef] < level {
		id_top[fdef] = level
	}
}

id_mark_name :: proc(name: u32, level: u8) {
	if id_top_name[name] < level {
		id_top_name[name] = level
	}
}

id_collect_returns :: proc(ref: u32, f: u32) {
	for s in list_get(ref) {
		sn := nodes[s]
		#partial switch sn.kind {
		case .Return:
			append(&id_ret_pairs, [2]u32{f, s})
		case .If:
			id_collect_returns(sn.b, f)
			id_collect_returns(sn.c, f)
		case .While:
			id_collect_returns(sn.b, f)
		case .For:
			id_collect_returns(sn.c, f)
		case .Try:
			id_collect_returns(sn.a, f)
			for h in list_get(sn.b) {
				id_collect_returns(nodes[h].c, f)
			}
			id_collect_returns(sn.c, f)
			id_collect_returns(sn.d, f)
		}
	}
}

id_find_escapes :: proc() {
	is_callee := make([]bool, len(nodes), context.temp_allocator)
	is_base := make([]bool, len(nodes), context.temp_allocator)
	is_quiet := make([]bool, len(nodes), context.temp_allocator) // a class name that cannot be called from here: an attribute object, a comparison operand, an isinstance argument
	for i in 1 ..< len(nodes) {
		cn := nodes[i]
		if cn.kind == .Call {
			is_callee[cn.a] = true
			if cn.builtin == .Isinstance || cn.builtin == .Issubclass || cn.builtin == .Cls_Set_Names {
				for x in list_get(cn.b) {
					is_quiet[x] = true
					if nodes[x].kind == .Tuple_Display {
						for w in list_get(nodes[x].a) {
							is_quiet[w] = true
						}
					}
				}
			}
		} else if cn.kind == .Class_Def {
			for b in list_get(cn.e) {
				is_base[b] = true
			}
		} else if cn.kind == .Attribute {
			is_quiet[cn.a] = true
		} else if cn.kind == .Compare {
			is_quiet[cn.a] = true
			ops := list_get(cn.b)
			for k := 1; k < len(ops); k += 2 {
				is_quiet[ops[k]] = true
			}
		}
	}
	for i in 1 ..< len(nodes) {
		en := nodes[i]
		#partial switch en.kind {
		case .Name:
			s := en.b
			if is_callee[i] || is_base[i] || s == 0 || int(s) >= len(symbols) {
				continue
			}
			#partial switch symbols[s].kind {
			case .Func:
				id_mark_top(symbols[s].node, 2)
			case .Class:
				if !is_quiet[i] {
					id_init_top = true
				}
			}
		case .Attribute:
			on_class := false
			if nodes[en.a].kind == .Name {
				os := nodes[en.a].b
				on_class = os != 0 && int(os) < len(symbols) && symbols[os].kind == .Class
			}
			if on_class {
				id_mark_name(en.b, 2)
			} else if !is_callee[i] {
				id_mark_name(en.b, 1)
			}
		case .Call:
			if en.builtin == .Globals {
				id_all_top = true
			} else if en.builtin == .Getattr {
				args := list_get(en.b)
				if len(args) >= 2 && nodes[args[1]].kind == .Str_Lit {
					id_mark_name(nodes[args[1]].a, 2)
				} else {
					id_all_meth = true
				}
			}
		}
	}
	init_name := intern("__init__")
	for m in id_methods() {
		id_is_method[m.node] = true
		id_known[m.name] = true
		if id_all_meth {
			id_mark_top(m.node, 2)
		}
		if id_top_name[m.name] != 0 {
			id_mark_top(m.node, id_top_name[m.name])
		}
		if id_init_top && m.name == init_name {
			id_mark_top(m.node, 1)
		}
		if m.name != init_name && ck_is_special(m.name) {
			id_special[m.node] = true
		}
		text := intern_get(m.name)
		if text == "__iter__" || text == "__next__" || text == "__getitem__" {
			id_user_seq = true
		}
	}
	for ti in 0 ..< len(ck_tmpls) {
		t := ck_tmpls[ti]
		if t.slot || t.escapes || t.lambda_node != 0 {
			id_mark_top(t.node, 2)
			for inst in ck_insts {
				if inst.tmpl == ti {
					id_mark_top(inst.node, 2)
				}
			}
		}
	}
}

id_sweep :: proc() {
	for i in 1 ..< len(nodes) {
		sn := u32(i)
		nd := nodes[sn]
		#partial switch nd.kind {
		case .Assign:
			v := id_av(nd.b)
			id_store_target(nd.a, v)
			for t in list_get(nd.c) {
				id_store_target(t, v)
			}
		case .Ann_Assign:
			if nd.c != 0 {
				id_store_target(nd.a, id_av(nd.c))
			}
		case .Aug_Assign:
			id_store_target(nd.a, ID_PRIM)
		case .For, .Comp_For:
			id_store_target(nd.a, id_elem_of(nd.b))
			if nd.kind == .Comp_For {
				id_or_sym(nd.d, id_elem_of(nd.b))
			}
		case .Func_Def:
			params := list_get(nd.b)
			lvl := id_top[sn]
			if id_all_top {
				lvl = 2
			}
			first := 0
			if lvl == 1 && id_is_method[sn] {
				first = 1
			}
			for k := 0; k + 2 < len(params); k += 3 {
				idx := k / 3
				psym := params[k + 2]
				if (lvl != 0 && idx >= first) || (id_special[sn] && idx >= 1) {
					id_or_sym(psym, ID_PRIM)
				}
				_, dflt := param_split(params[k + 1])
				if dflt != 0 {
					id_or_sym(psym, id_av(dflt))
				}
			}
		case .Class_Def:
			for st in list_get(nd.b) {
				sd := nodes[st]
				if sd.kind == .Assign {
					v := id_av(sd.b)
					if nodes[sd.a].kind == .Name {
						id_or_field(nodes[sd.a].a, v)
					}
					for t in list_get(sd.c) {
						if nodes[t].kind == .Name {
							id_or_field(nodes[t].a, v)
						}
					}
				} else if sd.kind == .Ann_Assign && sd.c != 0 && nodes[sd.a].kind == .Name {
					id_or_field(nodes[sd.a].a, id_av(sd.c))
				}
			}
		case .Call:
			id_call_effects(nd)
		}
	}
	for pr in id_ret_pairs {
		rn := nodes[pr[1]]
		if rn.a == 0 {
			continue
		}
		v := id_av(rn.a)
		if id_ret_av[pr[0]] | v != id_ret_av[pr[0]] {
			id_ret_av[pr[0]] |= v
			id_changed = true
		}
	}
}

id_run :: proc() {
	id_sym_av = make([]u8, len(symbols))
	id_field_av = make(map[u32]u8)
	id_known = make(map[u32]bool)
	id_ret_av = make(map[u32]u8)
	id_top = make(map[u32]u8)
	id_top_name = make(map[u32]u8)
	id_special = make(map[u32]bool)
	id_is_method = make(map[u32]bool)
	id_g, id_attr_any, id_glob_any = 0, 0, 0
	id_user_seq, id_all_top, id_all_meth, id_init_top = false, false, false, false
	clear(&id_ret_pairs)
	for i in 1 ..< len(nodes) {
		if nodes[i].kind == .Func_Def {
			id_collect_returns(nodes[i].c, u32(i))
		}
	}
	id_find_escapes()
	for {
		id_changed = false
		id_sweep()
		if !id_changed {
			break
		}
	}
}

// The links of `is` / `is not` that the static types left open: refused when both operands may hold an int, float, str or tuple.
ck_identity_resolve :: proc() {
	if len(ck_identity_pending) == 0 {
		return
	}
	id_run()
	for rec in ck_identity_pending {
		if id_av(rec.left) & ID_S != 0 && id_av(rec.right) & ID_S != 0 {
			fatal(nodes[rec.right].pos, "'is' / 'is not' between %s and %s: the identity of ints, floats, strs and tuples depends on CPython's object caching, which canopy does not model, and both operands may hold such a value (compare with '==', or use None, objects, lists, dicts, sets, the same variable, or an int literal from -5 to 1024, '' or ())", type_name(rec.lt), type_name(rec.rt))
		}
	}
}
