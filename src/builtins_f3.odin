package main

import "core:fmt"
import "core:slice"
import "core:strings"

// The builtin functions of milestone F3 that are one runtime call on boxed arguments: callable, hash, id, divmod, pow, round, bin, oct, hex and
// ascii (Builtin.Misc_Fn; the function is chosen by the callee's name; runtime/rt_f3.inc, docs/DESIGN.md "Builtins of the stdlib closure (F3)").
// Every argument is evaluated and boxed, the runtime does the work with CPython's results and error texts, and the call has a fixed static type
// where CPython's result type is fixed (callable: bool, hash and id: int, bin oct hex ascii: str, divmod: tuple) and the Value type otherwise
// (pow; round, whose result is an int or a float by the values). The argument counts are checked here, keyword arguments are refused (ck_args).

// `pow(a, b)` is `a ** b`, so it follows the same rule: a negative base with a fractional exponent is a complex number in Python and canopy has
// none, so the call is refused unless the operands prove it cannot happen (the person's decision for `**`, applied by ck_pow_type and
// ck_dyn_pow_ok). The three-argument form takes ints only (a float raises TypeError at run time), so it has no complex result.
ck_pow_builtin_complex :: proc(lt, rt: Type_Id, lhs, rhs: u32, pos: u32) {
	if lt == TY_INVALID || rt == TY_INVALID {
		return
	}
	if lt == TY_COMPLEX || rt == TY_COMPLEX {
		return
	}
	if ck_is_dyn(lt) || ck_is_dyn(rt) {
		if (lt == TY_VALUE || rt == TY_VALUE) && !ck_dyn_pow_ok(rt, lhs, rhs) && !ld_pos_is_lib_or_tp(pos) {
			_ = ck_unsupported(pos, "pow() with a Value operand needs a non-negative literal base, an int exponent or a constant whole-number exponent (a negative base with a fractional float exponent is a complex number in Python)")
		}
		return
	}
	if ck_mask(lt) != 0 && ck_mask(rt) != 0 {
		_ = ck_pow_type(lt, rt, lhs, rhs, pos)
	}
}

ck_misc_kw_slots :: proc(nd: Node, name: string, pnames: []string, min_req: int) -> (slots: [3]u32, count: int) {
	pos_args := list_get(nd.b)
	kws := list_get(nd.c)
	if len(pos_args) > len(pnames) {
		fatal(nd.pos, "%s() takes at most %d arguments (%d given)", name, len(pnames), len(pos_args))
	}
	for arg, i in pos_args {
		slots[i] = arg
	}
	for i := 0; i + 1 < len(kws); i += 2 {
		kname := intern_get(kws[i])
		idx := -1
		for pn, j in pnames {
			if pn == kname {
				idx = j
				break
			}
		}
		if idx < 0 {
			fatal(nd.pos, "'%s' is an invalid keyword argument for %s()", kname, name)
		}
		if slots[idx] != 0 {
			fatal(nd.pos, "argument for %s() given by name ('%s') and position (%d)", name, kname, idx + 1)
		}
		slots[idx] = kws[i + 1]
	}
	for i in 0 ..< min_req {
		if slots[i] == 0 {
			fatal(nd.pos, "%s() missing required argument '%s' (pos %d)", name, pnames[i], i + 1)
		}
	}
	count = len(pnames)
	for count > min_req && slots[count - 1] == 0 {
		count -= 1
	}
	return
}

ck_misc_builtin :: proc(nd: Node, name: string) -> Type_Id {
	switch name {
	case "callable":
		args := ck_args(nd, name, 1, 1)
		ck_expr(args[0], false)
		return TY_BOOL
	case "hash", "id":
		args := ck_args(nd, name, 1, 1)
		ck_expr(args[0], false)
		return TY_INT
	case "bin", "oct", "hex", "ascii":
		args := ck_args(nd, name, 1, 1)
		ck_expr(args[0], false)
		return TY_STR
	case "dir":
		args := ck_args(nd, name, 0, 1)
		if len(args) == 0 {
			if ck_cbody_ns_sym == 0 {
				if ck_cur_func != 0 {
					if !ck_dir_funcs[ck_cur_func] {
						ck_dir_funcs[ck_cur_func] = true
						ck_changed = true
					}
				} else {
					mi, _ := ld_module_of_pos(nd.pos)
					if !ck_dir_mods[mi] {
						ck_dir_mods[mi] = true
						ck_changed = true
					}
				}
			}
			return TY_LIST
		}
		t := ck_expr(args[0], false)
		mark_cls_dir :: proc(cid: int) {
			if cid < 0 || cid >= len(classes) {
				return
			}
			for m in classes[cid].methods {
				ck_mark_slot(cid, cmethods[m].name)
			}
			for b in classes[cid].bases {
				if b.cid >= 0 {
					mark_cls_dir(b.cid)
				}
			}
		}
		if t != TY_INVALID {
			if types[t].kind == .Instance || types[t].kind == .Class_Obj {
				mark_cls_dir(int(types[t].a))
			} else if t == TY_VALUE {
				for cid := 0; cid < len(classes); cid += 1 {
					mark_cls_dir(cid)
				}
			}
		}
		return TY_LIST
	case "divmod":
		args := ck_args(nd, name, 2, 2)
		t0 := ck_expr(args[0], false)
		t1 := ck_expr(args[1], false)
		if t0 == TY_INVALID || t1 == TY_INVALID {
			return TY_INVALID
		}
		if (t0 == TY_INT || t0 == TY_BOOL || t0 == TY_FLOAT) && (t1 == TY_INT || t1 == TY_BOOL || t1 == TY_FLOAT) {
			return TY_TUPLE
		}
		return TY_VALUE
	case "pow":
		slots, argc := ck_misc_kw_slots(nd, name, []string{"base", "exp", "mod"}, 2)
		arg_types: [3]Type_Id
		for i in 0 ..< argc {
			arg_types[i] = ck_expr(slots[i], false)
		}
		// pow(a, b, None) means pow(a, b) (rt_f3_pow), and a third argument of unknown type may hold None: both follow the rule of `**` as well
		if argc == 2 || arg_types[2] == TY_NONE || arg_types[2] == TY_VALUE {
			ck_pow_builtin_complex(arg_types[0], arg_types[1], slots[0], slots[1], nd.pos)
		}
		return TY_VALUE
	case "round":
		slots, argc := ck_misc_kw_slots(nd, name, []string{"number", "ndigits"}, 1)
		first := ck_expr(slots[0], false)
		second := TY_NONE
		if argc == 2 {
			second = ck_expr(slots[1], false)
		}
		if first == TY_INVALID || second == TY_INVALID {
			return TY_INVALID
		}
		#partial switch types[first].kind {
		case .Int, .Bool:
			return TY_INT
		case .Float:
			#partial switch types[second].kind {
			case .None:
				return TY_INT
			case .Int, .Bool:
				return TY_FLOAT
			}
		}
		return TY_VALUE
	case "input":
		args := ck_args(nd, name, 0, 1)
		if len(args) == 1 {
			ck_expr(args[0], false)
		}
		return TY_STR
	}
	fatal(nd.pos, "internal error: unknown F3 builtin '%s'", name)
}

// rt_f3_<name>(array of the boxed arguments, count): a Value, converted to the call's static type.
em_misc_call :: proc(n: Node) -> string {
	name := intern_get(nodes[n.a].a)
	args := list_get(n.b)
	if name == "dir" && len(args) == 0 {
		return em_dir_zero(n)
	}
	if n.c == 0 {
		arr := em_array(em_elements(args))
		r := em_temp(TY_VALUE, fmt.tprintf("rt_f3_%s(%s, %d)", name, arr, len(args)))
		return em_coerce_atom(r, TY_VALUE, n.type, n.pos)
	}
	pnames: []string
	switch name {
	case "round":
		pnames = []string{"number", "ndigits"}
	case "pow":
		pnames = []string{"base", "exp", "mod"}
	}
	slot_vals: [3]string
	for arg, i in args {
		slot_vals[i] = em_box(em_lower(arg), nodes[arg].type)
	}
	kws := list_get(n.c)
	for i := 0; i + 1 < len(kws); i += 2 {
		kname := intern_get(kws[i])
		val := em_box(em_lower(kws[i + 1]), nodes[kws[i + 1]].type)
		for pn, j in pnames {
			if pn == kname {
				slot_vals[j] = val
				break
			}
		}
	}
	count := len(pnames)
	for count > 0 && slot_vals[count - 1] == "" {
		count -= 1
	}
	arr := em_array(slot_vals[:count])
	r := em_temp(TY_VALUE, fmt.tprintf("rt_f3_%s(%s, %d)", name, arr, count))
	return em_coerce_atom(r, TY_VALUE, n.type, n.pos)
}

// 0-argument dir(): sorted list of currently-bound names in the current class, function, or module scope.
em_dir_zero :: proc(n: Node) -> string {
	if em_cbody_ns_sym != 0 {
		ns_sym := symbols[em_cbody_ns_sym]
		ns_c := fmt.tprintf("py_%s", intern_get(ns_sym.name))
		r := em_temp(TY_VALUE, fmt.tprintf("rt_f3_dir_dict(%s)", em_box(ns_c, ns_sym.type)))
		return em_coerce_atom(r, TY_VALUE, n.type, n.pos)
	}
	Entry :: struct {
		py_name: string,
		cond:    string, // empty means always bound
	}
	entries := make([dynamic]Entry, 0, 16, context.temp_allocator)
	seen := make(map[string]int, 16, context.temp_allocator)
	add_entry :: proc(entries: ^[dynamic]Entry, seen: ^map[string]int, py_name, cond: string) {
		if idx, ok := seen[py_name]; ok {
			if entries[idx].cond == "" && cond != "" {
				return
			}
			entries[idx].cond = cond
			return
		}
		seen[py_name] = len(entries^)
		append(entries, Entry{py_name, cond})
	}
	if em_cur_func != 0 {
		fn_node := nodes[em_cur_func]
		params := list_get(fn_node.b)
		declared := make(map[u32]bool, 16, context.temp_allocator)
		for k in 0 ..< len(params) / 3 {
			pid := params[3 * k]
			declared[pid] = true
			pname := intern_get(pid)
			if strings.has_prefix(pname, "__canopy_") {
				continue
			}
			psym := params[3 * k + 2]
			cond := em_flag_name(psym) if (psym != 0 && symbols[psym].needs_set_flag) else ""
			add_entry(&entries, &seen, pname, cond)
		}
		if locals, ok := em_func_locals[em_cur_func]; ok {
			for lid in locals {
				lsym := symbols[lid]
				if declared[lsym.name] {
					continue
				}
				declared[lsym.name] = true
				lname := intern_get(lsym.name)
				if strings.has_prefix(lname, "__canopy_cl_") {
					orig := lname[len("__canopy_cl_"):]
					if !strings.has_prefix(orig, "__canopy_") {
						cond := fmt.tprintf("(py_%s != NULL && py_%s->len > 0)", lname, lname)
						add_entry(&entries, &seen, orig, cond)
					}
					continue
				}
				if strings.has_prefix(lname, "__canopy_") {
					continue
				}
				cond := em_flag_name(lid) if lsym.needs_set_flag else ""
				add_entry(&entries, &seen, lname, cond)
			}
		}
	} else {
		mi, _ := ld_module_of_pos(n.pos)
		prefix := "" if mi == 0 else fmt.tprintf("__canopy_m%d_", mi)
		for d in ([6]string{"__builtins__", "__doc__", "__loader__", "__name__", "__package__", "__spec__"}) {
			add_entry(&entries, &seen, d, "")
		}
		if mi == 0 || (mi < len(ld_modules) && ld_modules[mi].path != "" && !ld_modules[mi].is_namespace) {
			add_entry(&entries, &seen, "__file__", "")
		}
		for gsym, gid in symbols {
			if gsym.kind != .Global && gsym.kind != .Func && gsym.kind != .Class {
				continue
			}
			sname := intern_get(gsym.name)
			py_name := ""
			if mi == 0 {
				if strings.has_prefix(sname, "__canopy_") || strings.has_prefix(sname, "__genexpr_") || strings.has_prefix(sname, "__comp_") {
					continue
				}
				py_name = sname
			} else {
				if !strings.has_prefix(sname, prefix) {
					continue
				}
				py_name = sname[len(prefix):]
				if strings.has_prefix(py_name, "__canopy_") || strings.has_prefix(py_name, "__genexpr_") || strings.has_prefix(py_name, "__comp_") {
					continue
				}
			}
			if gsym.kind == .Global {
				cond := em_flag_name(u32(gid)) if gsym.needs_set_flag else ""
				add_entry(&entries, &seen, py_name, cond)
			} else {
				if gsym.node == 0 || nodes[gsym.node].pos < n.pos {
					add_entry(&entries, &seen, py_name, "")
				}
			}
		}
		if mi == 0 {
			for alias_id in ck_mod_aliases {
				aname := intern_get(alias_id)
				if !strings.has_prefix(aname, "__canopy_") {
					add_entry(&entries, &seen, aname, "")
				}
			}
		} else if mi < len(ld_modules) {
			for bname in ld_modules[mi].user_aliases {
				bn := intern_get(bname)
				if !strings.has_prefix(bn, "__canopy_") {
					add_entry(&entries, &seen, bn, "")
				}
			}
			for bname in ld_modules[mi].native_names {
				bn := intern_get(bname)
				if !strings.has_prefix(bn, "__canopy_") {
					add_entry(&entries, &seen, bn, "")
				}
			}
		}
	}
	slice.sort_by(entries[:], proc(a, b: Entry) -> bool {
		return a.py_name < b.py_name
	})
	l := em_temp(TY_LIST, "rt_list_new()")
	for e in entries {
		lit := fmt.tprintf("rt_val_str(%s)", em_str_lit_text(e.py_name))
		if e.cond != "" {
			em_ln("if (", e.cond, ") rt_list_append(", l, ", ", lit, ");")
		} else {
			em_ln("rt_list_append(", l, ", ", lit, ");")
		}
	}
	return em_coerce_atom(l, TY_LIST, n.type, n.pos)
}
