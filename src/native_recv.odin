package main

// Receivers that a native core made. `r = _random.Random(1); r.seed(3)`: the receiver is a Value for the checker, and a method call on a Value
// whose name is also a method of a class of the program is resolved by name at run time and may run that user method, so the execution-order rule
// (ck_check_calls) treats it as a call of every such method. When the receiver is certainly an object of a native core, the call runs the C method
// and never a method of the program: ck_native_name_call does not note the user methods.
//
// "Certainly" is syntactic and conservative. A receiver is native when it is a call of a native class (`_random.Random(...)`, or a name that is
// bound exactly once in the whole program to such an attribute: `from _random import Random` makes `Random = <hidden alias>.Random`), or a module
// variable bound exactly once to such a call. A name bound twice, by a def or a class, in a for, an augmented or annotated assignment, an import or
// in a tuple target is not native for this rule (the call keeps the old, stricter treatment). The method must be one of the methods the module lists
// in NATIVE_MODULES.

NATIVE_BINDING_MULTI :: max(u32)

native_bindings:       map[u32]u32 // interned name -> single plain-assign value node, or NATIVE_BINDING_MULTI when bound >= 2 times / non-plain
native_bindings_ready: bool

native_mark_target_multi :: proc(target: u32) {
	if target == 0 {
		return
	}
	nd := nodes[target]
	#partial switch nd.kind {
	case .Name:
		native_bindings[nd.a] = NATIVE_BINDING_MULTI
	case .Tuple_Display, .List_Display:
		for e in list_get(nd.a) {
			native_mark_target_multi(e)
		}
	case .Starred:
		native_mark_target_multi(nd.a)
	}
}

// Single-pass precomputation of native_single_binding over the parsed AST (called once in ck_init before ck_copy_func clones bodies).
native_bindings_build :: proc() {
	if native_bindings == nil {
		native_bindings = make(map[u32]u32)
	} else {
		clear(&native_bindings)
	}
	native_bindings_ready = true
	for i in 1 ..< len(nodes) {
		nd := nodes[i]
		#partial switch nd.kind {
		case .Assign:
			extra := list_get(nd.c)
			if nd.a != 0 && nodes[nd.a].kind == .Name && len(extra) == 0 {
				nm := nodes[nd.a].a
				if _, exists := native_bindings[nm]; exists {
					native_bindings[nm] = NATIVE_BINDING_MULTI
				} else {
					native_bindings[nm] = nd.b
				}
			} else {
				native_mark_target_multi(nd.a)
				for t in extra {
					native_mark_target_multi(t)
				}
			}
		case .Ann_Assign, .Aug_Assign, .For:
			native_mark_target_multi(nd.a)
		case .Func_Def, .Class_Def:
			native_bindings[nd.a] = NATIVE_BINDING_MULTI
		case .Import:
			words := list_get(nd.a)
			for k := 0; k + 1 < len(words); k += 2 {
				bound := words[k + 1] if words[k + 1] != 0 else words[k]
				native_bindings[bound] = NATIVE_BINDING_MULTI
			}
		case .Import_From:
			// a `from m import a` of a native core was rewritten into assignments (native_desugar_block): the node is no longer in the program
			if nd.b == 0 && nd.a != 0 && native_find(intern_get(nd.a)) >= 0 {
				continue
			}
			names := list_get(nd.c)
			for k := 0; k + 1 < len(names); k += 2 {
				bound := names[k + 1] if names[k + 1] != 0 else names[k]
				native_bindings[bound] = NATIVE_BINDING_MULTI
			}
		}
	}
}

// The value of the one plain assignment `name = value` of the program, ok = false when the name is bound by anything else or more than once.
native_single_binding :: proc(name: u32) -> (value: u32, ok: bool) {
	if !native_bindings_ready {
		native_bindings_build()
	}
	v, found := native_bindings[name]
	if !found || v == NATIVE_BINDING_MULTI {
		return 0, false
	}
	return v, true
}

// The index in NATIVE_MODULES of the module whose attribute `n` is (`_random.Random`, or a module variable bound once to one), -1 otherwise.
native_class_module :: proc(n: u32, depth: int) -> int {
	if n == 0 || depth > 8 {
		return -1
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Attribute:
		if alias, found := ck_module_alias_of(nd.a); found && alias.kind == .Native {
			return native_find(intern_get(alias.native))
		}
	case .Name:
		if sym, found := ck_glob_get(nd.a); found && symbols[sym].kind == .Global {
			if value, ok := native_single_binding(nd.a); ok {
				return native_class_module(value, depth + 1)
			}
		}
	}
	return -1
}

// The index in NATIVE_MODULES of the module that made the object `n` evaluates to, -1 when that is not certain.
native_value_module :: proc(n: u32, depth: int) -> int {
	if n == 0 || depth > 8 {
		return -1
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Call:
		return native_class_module(nd.a, depth + 1)
	case .Name:
		if sym, found := ck_glob_get(nd.a); found && symbols[sym].kind == .Global {
			if value, ok := native_single_binding(nd.a); ok {
				return native_value_module(value, depth + 1)
			}
		}
	}
	return -1
}

// Is `recv.method(...)` a call of a method of a native object (see the top of this file)? recv has been checked already.
native_receiver_has :: proc(recv: u32, method: u32) -> bool {
	nd := nodes[recv]
	mi := -1
	if nd.kind == .Name {
		lsym, lfound := ck_lookup_opt(nd.a, ld_pos_is_lib_or_tp(nd.pos))
		if !lfound || symbols[lsym].kind != .Global {
			return false
		}
		mi = native_value_module(recv, 0)
	} else if nd.kind == .Call {
		mi = native_value_module(recv, 0)
	}
	if mi < 0 {
		return false
	}
	text := intern_get(method)
	for known in NATIVE_MODULES[mi].methods {
		if known == text {
			return true
		}
	}
	return false
}

// `recv.name(args)` on a native object: the call goes through the name at run time like ck_user_name_call, and nothing of the program is a callee.
ck_native_name_call :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	nodes[n].d = u32(Method.Value_Method)
	nodes[n].e = 1 if nd.c != 0 else 0
	for arg in list_get(nd.b) {
		ck_expr(arg, false)
	}
	ck_kw_values(nd)
	return TY_VALUE
}
