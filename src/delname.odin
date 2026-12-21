package main

// F11: `del name` and `del (a, b)`.
// A deleted variable is unbound until its next assignment: the checker clears its "definitely assigned" bit (it stays
// "possibly assigned"), so a later read gets Maybe_Unbound and the emitter's `py_<name>_set` flag decides at run time
// (NameError at module level, UnboundLocalError in a function). The emitter clears the flag.

// The parser side: one target of a `del`, a tuple or list of targets giving each of its elements.
p_del_add :: proc(targets: ^[dynamic]u32, t: u32, tpos: u32) {
	#partial switch nodes[t].kind {
	case .Subscript, .Attribute, .Name:
		append(targets, t)
	case .Tuple_Display, .List_Display:
		for e in list_get(nodes[t].a) {
			p_del_add(targets, e, nodes[e].pos)
		}
	case .Call:
		p_fail(tpos, "cannot delete function call")
	case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit:
		p_fail(tpos, "cannot delete literal")
	case:
		p_fail(tpos, "cannot delete this expression")
	}
}

// The symbol of a Name that a `del` (or a loop that contains one) works on; not ok when the name is not a variable of
// the scope being checked.
ck_del_sym :: proc(target: u32) -> (sym: u32, ok: bool) {
	if nodes[target].kind != .Name {
		return 0, false
	}
	name := nodes[target].a
	if ck_cur_func != 0 {
		return ck_local_get(name)
	}
	existing, found := ck_glob_get(name)
	if !found || symbols[existing].kind != .Global {
		return 0, false
	}
	return existing, true
}

ck_bits_clear :: proc(bits: ^[dynamic]u64, sym: u32) {
	if sym < ck_flow_base {
		return
	}
	idx := sym - ck_flow_base
	word := int(idx / 64)
	if word < len(bits^) {
		bits[word] &= ~(u64(1) << (idx % 64))
	}
}

// The pre-scan of a loop or `try` body: a deleted name is possibly assigned and no longer definitely assigned where
// the body starts (the body may have run before, or have raised after the `del`).
ck_kill_name :: proc(target: u32) {
	sym, ok := ck_del_sym(target)
	if !ok {
		return
	}
	ck_bits_set(&ck_flow.may, sym)
	ck_bits_clear(&ck_flow.must, sym)
}

// A CPython Lib module that deletes a module-level helper function or class once it has used it (`def _f(): pass` / `FunctionType = type(_f)` /
// `del _f`): the statement is accepted and does nothing; the program's own code stays an error. A read of the name after the `del` finds the
// function instead of raising NameError (docs/GAPS.md).
ck_lib_del_ok :: proc(target: u32) -> bool {
	nd := nodes[target]
	if ck_cur_func != 0 || !ld_pos_is_lib_or_tp(nd.pos) {
		return false
	}
	nodes[target].b = 0
	return true
}

// `del name`.
ck_del_name :: proc(target: u32) {
	nd := nodes[target]
	// os.py: `import posix` ... `del posix`, _pydecimal.py: `import sys` ... `del sys`:
	// deleting an imported module or imported name at module top level (in Lib, third-party or user modules).
	in_mod_top := ck_cur_func == 0 || ck_has_prefix(intern_get(nodes[ck_cur_func].a), "__canopy_init_")
	in_lib_top := in_mod_top && ld_pos_is_lib_or_tp(nd.pos)
	if in_mod_top {
		_, is_alias := ck_mod_aliases[nd.a]
		_, is_from := ck_from_pos[nd.a]
		is_sys := ck_sys_imported && nd.a == ck_nm.sys
		if is_alias || is_from || is_sys {
			nodes[target].b = 0
			return
		}
	}
	ck_check_reserved(nd.a, nd.pos, "delete")
	text := intern_get(nd.a)
	sym, ok := ck_del_sym(target)
	if !ok {
		if ck_cur_func != 0 {
			if in_lib_top {
				nodes[target].b = 0
				return
			}
			if _, is_global := ck_glob_get(nd.a); is_global {
				fatal(nd.pos, "cannot delete '%s' in a function: it is a module variable ('del' would make it local to the function)", text)
			}
			fatal(nd.pos, "cannot delete '%s': it is not a variable assigned in this function", text)
		}
		if existing, found := ck_glob_get(nd.a); found {
			if symbols[existing].kind == .Func {
				if ck_lib_del_ok(target) {
					return
				}
				fatal(nd.pos, "cannot delete '%s': it is a function (deleting a function or a class is not supported)", text)
			}
			if symbols[existing].kind == .Class {
				if ck_lib_del_ok(target) {
					return
				}
				fatal(nd.pos, "cannot delete '%s': it is a class (deleting a function or a class is not supported)", text)
			}
		}
		if ld_pos_is_lib_or_tp(nd.pos) {
			nodes[target].b = 0
			return
		}
		fatal(nd.pos, "undefined name '%s': name '%s' is not defined here", text, text)
	}
	ck_check_assigned(target, sym)
	nodes[target].b = sym
	nodes[target].type = symbols[sym].type
	ck_bits_set(&ck_flow.may, sym)
	ck_bits_clear(&ck_flow.must, sym)
	ck_bits_clear(&ck_flow.live, sym)
}

// The emitter side: the variable becomes unbound again (a read of an unbound variable that may have been assigned
// checks the flag).
em_del_name :: proc(tn: Node) {
	if .Maybe_Unbound in tn.flags {
		em_unbound_check(tn)
	}
	if tn.b != 0 && symbols[tn.b].needs_set_flag {
		em_ln(em_flag_name(tn.b), " = false;")
	}
}
