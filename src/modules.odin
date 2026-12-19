package main

import "core:fmt"

// Milestone 4: the built-in math module. math is C in CPython (Modules/mathmodule.c, mathintegermodule.c), so it is a native
// core here too: the checker recognises imports and module attributes in this file, the emitter calls runtime/rt_math.inc.
// Rule: a stdlib module that CPython writes in Python (Lib/*.py, for example random) is never rewritten in C here; it must
// come from compiling CPython's own .py file. Only parts that are C in CPython are written in C.

Module_Kind :: enum u8 {
	None,
	Math,
	Sys,
	Typing,
	Native, // a native core (src/native.odin): `Ck_Mod_Alias.native` is its interned name
}

Math_Fn :: enum u32 {
	Sqrt,
	Floor,
	Ceil,
	Trunc,
	Fabs,
	Pow,
	Exp,
	Log,
	Log2,
	Log10,
	Sin,
	Cos,
	Tan,
	Sinh,
	Cosh,
	Tanh,
	Asin,
	Acos,
	Atan,
	Atan2,
	Hypot,
	Degrees,
	Radians,
	Isnan,
	Isinf,
	Isfinite,
	Isclose,
	Copysign,
	Fmod,
	Modf,
	Frexp,
	Ldexp,
	Gcd,
	Lcm,
	Isqrt,
	Factorial,
	Comb,
	Perm,
	Prod,
	Fsum,
	Dist,
	Lgamma,
	Ulp,
}

Math_Const :: enum u32 {
	Pi,
	E,
	Tau,
	Inf,
	Nan,
}


math_fn_from_name :: proc(name: u32) -> (Math_Fn, bool) {
	switch intern_get(name) {
	case "sqrt": return .Sqrt, true
	case "floor": return .Floor, true
	case "ceil": return .Ceil, true
	case "trunc": return .Trunc, true
	case "fabs": return .Fabs, true
	case "pow": return .Pow, true
	case "exp": return .Exp, true
	case "log": return .Log, true
	case "log2": return .Log2, true
	case "log10": return .Log10, true
	case "sin": return .Sin, true
	case "cos": return .Cos, true
	case "tan": return .Tan, true
	case "sinh": return .Sinh, true
	case "cosh": return .Cosh, true
	case "tanh": return .Tanh, true
	case "asin": return .Asin, true
	case "acos": return .Acos, true
	case "atan": return .Atan, true
	case "atan2": return .Atan2, true
	case "hypot": return .Hypot, true
	case "degrees": return .Degrees, true
	case "radians": return .Radians, true
	case "isnan": return .Isnan, true
	case "isinf": return .Isinf, true
	case "isfinite": return .Isfinite, true
	case "isclose": return .Isclose, true
	case "copysign": return .Copysign, true
	case "fmod": return .Fmod, true
	case "modf": return .Modf, true
	case "frexp": return .Frexp, true
	case "ldexp": return .Ldexp, true
	case "gcd": return .Gcd, true
	case "lcm": return .Lcm, true
	case "isqrt": return .Isqrt, true
	case "factorial": return .Factorial, true
	case "comb": return .Comb, true
	case "perm": return .Perm, true
	case "prod": return .Prod, true
	case "fsum": return .Fsum, true
	case "dist": return .Dist, true
	case "lgamma": return .Lgamma, true
	case "ulp": return .Ulp, true
	}
	return .Sqrt, false
}

math_fn_text :: proc(fn: Math_Fn) -> string {
	switch fn {
	case .Sqrt: return "sqrt"
	case .Floor: return "floor"
	case .Ceil: return "ceil"
	case .Trunc: return "trunc"
	case .Fabs: return "fabs"
	case .Pow: return "pow"
	case .Exp: return "exp"
	case .Log: return "log"
	case .Log2: return "log2"
	case .Log10: return "log10"
	case .Sin: return "sin"
	case .Cos: return "cos"
	case .Tan: return "tan"
	case .Sinh: return "sinh"
	case .Cosh: return "cosh"
	case .Tanh: return "tanh"
	case .Asin: return "asin"
	case .Acos: return "acos"
	case .Atan: return "atan"
	case .Atan2: return "atan2"
	case .Hypot: return "hypot"
	case .Degrees: return "degrees"
	case .Radians: return "radians"
	case .Isnan: return "isnan"
	case .Isinf: return "isinf"
	case .Isfinite: return "isfinite"
	case .Isclose: return "isclose"
	case .Copysign: return "copysign"
	case .Fmod: return "fmod"
	case .Modf: return "modf"
	case .Frexp: return "frexp"
	case .Ldexp: return "ldexp"
	case .Gcd: return "gcd"
	case .Lcm: return "lcm"
	case .Isqrt: return "isqrt"
	case .Factorial: return "factorial"
	case .Comb: return "comb"
	case .Perm: return "perm"
	case .Prod: return "prod"
	case .Fsum: return "fsum"
	case .Dist: return "dist"
	case .Lgamma: return "lgamma"
	case .Ulp: return "ulp"
	}
	return "?"
}

math_const_from_name :: proc(name: u32) -> (Math_Const, bool) {
	switch intern_get(name) {
	case "pi": return .Pi, true
	case "e": return .E, true
	case "tau": return .Tau, true
	case "inf": return .Inf, true
	case "nan": return .Nan, true
	}
	return .Pi, false
}



@(private)
MOD_P_X := [1]string{"x"}
@(private)
MOD_P_XY := [2]string{"x", "y"}
@(private)
MOD_P_LOG := [2]string{"x", "base"}
@(private)
MOD_P_PERM := [2]string{"n", "k"}
@(private)
MOD_P_ISCLOSE := [4]string{"a", "b", "rel_tol", "abs_tol"}
@(private)
MOD_P_PROD := [2]string{"iterable", "start"}

Module_Call_Info :: struct {
	fname:       string,
	params:      []string,
	required:    int,
	kwonly_from: int, // positional arguments stop here; -1 means all params are positional
	kw_first:    int, // first parameter index that can be given by keyword
	allow_kw:    bool,
	variadic:    bool, // no fixed params; any number >= required positional arguments
}

module_call_info :: proc(id: u32) -> Module_Call_Info {
	fn := Math_Fn(id)
	fname := math_fn_text(fn)
	#partial switch fn {
	case .Sqrt, .Floor, .Ceil, .Trunc, .Fabs, .Exp, .Log2, .Log10, .Sin, .Cos, .Tan,
	     .Sinh, .Cosh, .Tanh,
	     .Asin, .Acos, .Atan, .Degrees, .Radians, .Isnan, .Isinf, .Isfinite,
	     .Modf, .Frexp, .Isqrt, .Factorial, .Fsum, .Lgamma, .Ulp:
		return Module_Call_Info{fname, MOD_P_X[:], 1, -1, 0, false, false}
	case .Pow, .Atan2, .Copysign, .Fmod, .Ldexp, .Comb, .Dist:
		return Module_Call_Info{fname, MOD_P_XY[:], 2, -1, 0, false, false}
	case .Log:
		return Module_Call_Info{fname, MOD_P_LOG[:], 1, -1, 0, false, false}
	case .Perm:
		return Module_Call_Info{fname, MOD_P_PERM[:], 1, -1, 0, false, false}
	case .Isclose:
		return Module_Call_Info{fname, MOD_P_ISCLOSE[:], 2, 2, 2, true, false}
	case .Prod:
		return Module_Call_Info{fname, MOD_P_PROD[:], 1, 1, 1, true, false}
	case .Hypot, .Gcd, .Lcm:
		return Module_Call_Info{fname, nil, 0, -1, 0, false, true}
	}
	return Module_Call_Info{}
}

math_call_result_type :: proc(fn: Math_Fn) -> Type_Id {
	#partial switch fn {
	case .Floor, .Ceil, .Trunc, .Gcd, .Lcm, .Isqrt, .Factorial, .Comb, .Perm:
		return TY_INT
	case .Isnan, .Isinf, .Isfinite, .Isclose:
		return TY_BOOL
	case .Modf, .Frexp:
		return TY_TUPLE
	case .Prod:
		return TY_VALUE
	case .Sqrt, .Fabs, .Pow, .Exp, .Log, .Log2, .Log10, .Sin, .Cos, .Tan, .Sinh, .Cosh, .Tanh,
	     .Asin, .Acos, .Atan, .Atan2, .Hypot, .Degrees, .Radians, .Copysign, .Fmod, .Ldexp, .Fsum, .Dist, .Lgamma, .Ulp:
		return TY_FLOAT
	}
	return TY_INVALID
}


// ---------------------------------------------------------------------------
// Checker-side global state of imports
// ---------------------------------------------------------------------------

Ck_Mod_Alias :: struct {
	kind: Module_Kind,
	native: u32, // kind .Native: the interned module name
	pos:  u32,
}

ck_mod_aliases: map[u32]Ck_Mod_Alias // module alias (import math [as m]) -> kind and position
ck_from_pos:    map[u32]u32          // a name imported with from m import n -> import position

ck_imports_init :: proc() {
	ck_mod_aliases = make(map[u32]Ck_Mod_Alias)
	ck_from_pos = make(map[u32]u32)
}

ck_imports_reset :: proc() {
	clear(&ck_mod_aliases)
	clear(&ck_from_pos)
	ck_name_flags_ready = false
}

ck_module_alias_of :: proc(n: u32) -> (Ck_Mod_Alias, bool) {
	if nodes[n].kind != .Name {
		return {}, false
	}
	name := nodes[n].a
	if ck_name_flags_ready {
		if int(name) >= len(ck_name_flags) || (ck_name_flags[name] & CK_NF_MOD_ALIAS) == 0 {
			return {}, false
		}
	} else if len(ck_mod_aliases) == 0 {
		return {}, false
	}
	for i := len(ck_comp_vars) - 1; i >= 0; i -= 1 {
		if ck_comp_vars[i][0] == name {
			return {}, false
		}
	}
	if ck_cur_func != 0 {
		if _, is_local := ck_locals[name]; is_local {
			return {}, false
		}
	}
	if alias, found := ck_mod_aliases[name]; found {
		return alias, true
	}
	return {}, false
}

ck_check_alias_use :: proc(n: u32) {
	if alias, found := ck_module_alias_of(n); found {
		if nodes[n].pos < alias.pos && !(ck_cur_func != 0 && ld_pos_is_lib_or_tp(nodes[n].pos)) {
			fatal(nodes[n].pos, "'%s' is used before its import", intern_get(nodes[n].a))
		}
	}
}

ck_bind_module_params :: proc(nd: Node, info: Module_Call_Info) -> (bound: []u32, present: []bool) {
	if info.variadic {
		if nd.c != 0 {
			fatal(nd.pos, "%s() takes no keyword arguments", info.fname)
		}
		args := list_get(nd.b)
		if len(args) < info.required {
			fatal(nd.pos, "%s() needs at least %d argument(s) but %d were given", info.fname, info.required, len(args))
		}
		return args, nil
	}
	nparams := len(info.params)
	bound = make([]u32, nparams, context.temp_allocator)
	present = make([]bool, nparams, context.temp_allocator)
	pos_args := list_get(nd.b)
	max_pos := nparams
	if info.kwonly_from >= 0 && info.kwonly_from < max_pos {
		max_pos = info.kwonly_from
	}
	if len(pos_args) > max_pos {
		fatal(nd.pos, "%s() takes %d positional argument(s) but %d were given", info.fname, max_pos, len(pos_args))
	}
	for arg, i in pos_args {
		bound[i] = arg
		present[i] = true
	}
	if nd.c != 0 {
		if !info.allow_kw {
			fatal(nd.pos, "%s() takes no keyword arguments", info.fname)
		}
		kw := list_get(nd.c)
		for k := 0; k + 1 < len(kw); k += 2 {
			kn := intern_get(kw[k])
			idx := -1
			for p, j in info.params {
				if p == kn {
					idx = j
					break
				}
			}
			if idx < 0 || idx < info.kw_first {
				fatal(nd.pos, "%s() got an unexpected keyword argument '%s'", info.fname, kn)
			}
			if present[idx] {
				fatal(nd.pos, "%s() got multiple values for argument '%s'", info.fname, kn)
			}
			bound[idx] = kw[k + 1]
			present[idx] = true
		}
	}
	for i in 0 ..< info.required {
		if !present[i] {
			fatal(nd.pos, "%s() missing required argument '%s'", info.fname, info.params[i])
		}
	}
	return bound, present
}

ck_eval_module_arg :: proc(arg: u32) -> Type_Id {
	if nodes[arg].kind == .Starred {
		ck_eval_module_arg(nodes[arg].a)
		nodes[arg].type = TY_VALUE
		return TY_VALUE
	}
	if ck_is_range_call(arg) {
		ck_range_call(arg)
		nodes[arg].type = TY_VALUE
		return TY_VALUE
	}
	return ck_expr(arg, false)
}

ck_eval_module_args :: proc(nd: Node) {
	for arg in list_get(nd.b) {
		ck_eval_module_arg(arg)
	}
	kw := list_get(nd.c)
	for k := 0; k + 1 < len(kw); k += 2 {
		ck_eval_module_arg(kw[k + 1])
	}
}

ck_module_call :: proc(n: u32, id: u32) -> Type_Id {
	nd := nodes[n]
	info := module_call_info(id)
	ck_bind_module_params(nd, info)
	ck_eval_module_args(nd)
	return math_call_result_type(Math_Fn(id))
}

// ---------------------------------------------------------------------------
// Emitter-side calls
// ---------------------------------------------------------------------------

em_module_value :: proc(arg: u32) -> string {
	if nodes[arg].kind == .Call && nodes[arg].builtin == .Range {
		start, stop, step := em_range_args(nodes[arg])
		return em_temp(TY_VALUE, fmt.tprintf("rt_val_rangep(%s, %s, %s)", start, stop, step))
	}
	v := em_lower(arg)
	return em_temp(TY_VALUE, em_box(v, nodes[arg].type))
}

em_bind_module_values :: proc(nd: Node, info: Module_Call_Info) -> (atoms: []string, present: []bool) {
	if info.variadic {
		args := list_get(nd.b)
		atoms = make([]string, len(args), context.temp_allocator)
		for arg, i in args {
			atoms[i] = em_module_value(arg)
		}
		present = make([]bool, len(args), context.temp_allocator)
		for i in 0 ..< len(args) {
			present[i] = true
		}
		return atoms, present
	}
	bound, pr := ck_bind_module_params(nd, info)
	vals := make(map[u32]string, 8, context.temp_allocator)
	for arg in list_get(nd.b) {
		vals[arg] = em_module_value(arg)
	}
	kw := list_get(nd.c)
	for k := 0; k + 1 < len(kw); k += 2 {
		vals[kw[k + 1]] = em_module_value(kw[k + 1])
	}
	atoms = make([]string, len(info.params), context.temp_allocator)
	present = make([]bool, len(info.params), context.temp_allocator)
	for i in 0 ..< len(info.params) {
		if pr[i] {
			atoms[i] = vals[bound[i]]
			present[i] = true
		}
	}
	return atoms, present
}

emm_module_call :: proc(n: Node) -> string {
	id := n.e
	info := module_call_info(id)
	fn := Math_Fn(id)
	if info.variadic && em_has_star(list_get(n.b)) {
		l := em_star_list(list_get(n.b))
		em_ln("rt_list_box(", l, ");")
		name := "rt_math_hypot"
		if fn == .Gcd { name = "rt_math_gcd" } else if fn == .Lcm { name = "rt_math_lcm" }
		t := math_call_result_type(fn)
		return em_temp(t, fmt.tprintf("%s(%s->len, %s->u.v)", name, l, l))
	}
	atoms, present := em_bind_module_values(n, info)
	#partial switch fn {
	case .Sqrt, .Fabs, .Exp, .Log2, .Log10, .Sin, .Cos, .Tan, .Sinh, .Cosh, .Tanh, .Asin, .Acos, .Atan, .Degrees, .Radians, .Fsum, .Lgamma, .Ulp:
		name := "rt_math_sqrt"
		#partial switch fn {
		case .Sqrt: name = "rt_math_sqrt"
		case .Fabs: name = "rt_math_fabs"
		case .Exp: name = "rt_math_exp"
		case .Log2: name = "rt_math_log2"
		case .Log10: name = "rt_math_log10"
		case .Sin: name = "rt_math_sin"
		case .Cos: name = "rt_math_cos"
		case .Tan: name = "rt_math_tan"
		case .Sinh: name = "rt_math_sinh"
		case .Cosh: name = "rt_math_cosh"
		case .Tanh: name = "rt_math_tanh"
		case .Asin: name = "rt_math_asin"
		case .Acos: name = "rt_math_acos"
		case .Atan: name = "rt_math_atan"
		case .Degrees: name = "rt_math_degrees"
		case .Radians: name = "rt_math_radians"
		case .Fsum: name = "rt_math_fsum"
		case .Lgamma: name = "rt_math_lgamma"
		case .Ulp: name = "rt_math_ulp"
		case: em_internal(n.pos, "unexpected unary math function")
		}
		return em_temp(TY_FLOAT, fmt.tprintf("%s(%s)", name, atoms[0]))
	case .Floor, .Ceil, .Trunc, .Isqrt, .Factorial:
		name := "rt_math_floor"
		#partial switch fn {
		case .Floor: name = "rt_math_floor"
		case .Ceil: name = "rt_math_ceil"
		case .Trunc: name = "rt_math_trunc"
		case .Isqrt: name = "rt_math_isqrt"
		case .Factorial: name = "rt_math_factorial"
		case: em_internal(n.pos, "unexpected integer math function")
		}
		return em_temp(TY_INT, fmt.tprintf("%s(%s)", name, atoms[0]))
	case .Isnan, .Isinf, .Isfinite:
		name := "rt_math_isnan"
		if fn == .Isinf { name = "rt_math_isinf" } else if fn == .Isfinite { name = "rt_math_isfinite" }
		return em_temp(TY_BOOL, fmt.tprintf("%s(%s)", name, atoms[0]))
	case .Pow, .Atan2, .Copysign, .Fmod, .Ldexp, .Comb, .Dist:
		name := "rt_math_pow"
		#partial switch fn {
		case .Pow: name = "rt_math_pow"
		case .Atan2: name = "rt_math_atan2"
		case .Copysign: name = "rt_math_copysign"
		case .Fmod: name = "rt_math_fmod"
		case .Ldexp: name = "rt_math_ldexp"
		case .Comb: name = "rt_math_comb"
		case .Dist: name = "rt_math_dist"
		case: em_internal(n.pos, "unexpected binary math function")
		}
		t := math_call_result_type(fn)
		return em_temp(t, fmt.tprintf("%s(%s, %s)", name, atoms[0], atoms[1]))
	case .Log:
		has_base := present[1]
		base := atoms[1] if has_base else "rt_val_none()"
		return em_temp(TY_FLOAT, fmt.tprintf("rt_math_log(%s, %d, %s)", atoms[0], int(has_base), base))
	case .Isclose:
		rel := atoms[2] if present[2] else "rt_val_float(1e-09)"
		abs := atoms[3] if present[3] else "rt_val_float(0.0)"
		return em_temp(TY_BOOL, fmt.tprintf("rt_math_isclose(%s, %s, %s, %s)", atoms[0], atoms[1], rel, abs))
	case .Perm:
		has_k := present[1]
		k := atoms[1] if has_k else "rt_val_none()"
		return em_temp(TY_INT, fmt.tprintf("rt_math_perm(%s, %d, %s)", atoms[0], int(has_k), k))
	case .Prod:
		start := atoms[1] if present[1] else "rt_val_int(1)"
		return em_temp(TY_VALUE, fmt.tprintf("rt_math_prod(%s, %s)", atoms[0], start))
	case .Modf:
		return em_temp(TY_TUPLE, fmt.tprintf("rt_math_modf(%s)", atoms[0]))
	case .Frexp:
		return em_temp(TY_TUPLE, fmt.tprintf("rt_math_frexp(%s)", atoms[0]))
	case .Hypot, .Gcd, .Lcm:
		nargs := len(atoms)
		arr := "NULL"
		if nargs > 0 {
			arr = em_array(atoms)
		}
		name := "rt_math_hypot"
		if fn == .Gcd { name = "rt_math_gcd" } else if fn == .Lcm { name = "rt_math_lcm" }
		t := math_call_result_type(fn)
		return em_temp(t, fmt.tprintf("%s(%d, %s)", name, nargs, arr))
	}
	em_internal(n.pos, "unhandled math function")
}
