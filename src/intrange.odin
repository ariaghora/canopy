package main

import vmem "core:mem/virtual"

// Plain-C11 integer interval / range analysis for the emitter (docs/DESIGN.md speed-recovery step 1).
//
// Computes a sound over-approximation `ir_node_range[node_id]` for integer expressions so the emitter
// can emit plain int64_t arithmetic, comparisons, shifts, and index extraction whenever the operands
// and result are provably within [INT64_MIN, INT64_MAX] with zero chance of C signed-overflow UB or
// missed arbitrary-precision big-int promotion (F13).
//
// An Int_Range with `has_lo && has_hi && lo <= hi` guarantees that at run time the rt_pint holds a
// plain int64_t (`big == NULL`, never heap `rt_big`) whose exact mathematical value lies in [lo, hi].
// Any missing bound (`!has_lo` or `!has_hi`) means unbounded in that direction (possibly big int).

Int_Range :: struct {
	has_lo: bool,
	has_hi: bool,
	lo:     i64,
	hi:     i64,
}

IR_TOP       :: Int_Range{false, false, 0, 0}
IR_MAX_ELEMS :: i64(max(i64) / 64) // RT_MAX_ELEMS in runtime/rt_cont.inc

ir_node_range: []Int_Range
ir_func_ret:   map[u32]Int_Range

ir_is_i64 :: proc(r: Int_Range) -> bool {
	return r.has_lo && r.has_hi && r.lo <= r.hi
}

ir_const :: proc(v: i64) -> Int_Range {
	return Int_Range{true, true, v, v}
}

ir_bounded :: proc(lo, hi: i64) -> Int_Range {
	if lo > hi {
		return IR_TOP
	}
	return Int_Range{true, true, lo, hi}
}

ir_range_of :: proc(node_id: u32) -> Int_Range {
	if int(node_id) < len(ir_node_range) {
		return ir_node_range[node_id]
	}
	return IR_TOP
}

ir_join :: proc(a, b: Int_Range) -> Int_Range {
	out: Int_Range
	if a.has_lo && b.has_lo {
		out.has_lo = true
		out.lo = min(a.lo, b.lo)
	}
	if a.has_hi && b.has_hi {
		out.has_hi = true
		out.hi = max(a.hi, b.hi)
	}
	return out
}

ir_meet :: proc(a, b: Int_Range) -> (Int_Range, bool) {
	out: Int_Range
	if a.has_lo && b.has_lo {
		out.has_lo = true
		out.lo = max(a.lo, b.lo)
	} else if a.has_lo {
		out.has_lo = true
		out.lo = a.lo
	} else if b.has_lo {
		out.has_lo = true
		out.lo = b.lo
	}
	if a.has_hi && b.has_hi {
		out.has_hi = true
		out.hi = min(a.hi, b.hi)
	} else if a.has_hi {
		out.has_hi = true
		out.hi = a.hi
	} else if b.has_hi {
		out.has_hi = true
		out.hi = b.hi
	}
	if out.has_lo && out.has_hi && out.lo > out.hi {
		return IR_TOP, false
	}
	return out, true
}

ir_subset :: proc(a, b: Int_Range) -> bool {
	if b.has_lo && (!a.has_lo || a.lo < b.lo) {
		return false
	}
	if b.has_hi && (!a.has_hi || a.hi > b.hi) {
		return false
	}
	return true
}

ir_isqrt :: proc(x: i64) -> i64 {
	if x <= 0 {
		return 0
	}
	u := u64(x)
	r: u64 = 0
	bit: u64 = u64(1) << 62
	for bit > u {
		bit >>= 2
	}
	for bit != 0 {
		if u >= r + bit {
			u -= r + bit
			r = (r >> 1) + bit
		} else {
			r >>= 1
		}
		bit >>= 2
	}
	return i64(r)
}

ir_py_fdiv :: proc(a, b: i64) -> i64 {
	q := a / b
	r := a % b
	if r != 0 && (r < 0) != (b < 0) {
		q -= 1
	}
	return q
}

ir_bit_ceil_mask :: proc(v: u64) -> i64 {
	if v == 0 {
		return 0
	}
	m := v
	m |= m >> 1
	m |= m >> 2
	m |= m >> 4
	m |= m >> 8
	m |= m >> 16
	m |= m >> 32
	if m > u64(max(i64)) {
		return max(i64)
	}
	return i64(m)
}

ir_add :: proc(a, b: Int_Range) -> Int_Range {
	out: Int_Range
	if a.has_lo && b.has_lo {
		lo := i128(a.lo) + i128(b.lo)
		if lo >= i128(min(i64)) && lo <= i128(max(i64)) {
			out.has_lo = true
			out.lo = i64(lo)
		}
	}
	if a.has_hi && b.has_hi {
		hi := i128(a.hi) + i128(b.hi)
		if hi >= i128(min(i64)) && hi <= i128(max(i64)) {
			out.has_hi = true
			out.hi = i64(hi)
		}
	}
	if out.has_lo && out.has_hi && out.lo > out.hi {
		return IR_TOP
	}
	return out
}

ir_sub :: proc(a, b: Int_Range) -> Int_Range {
	out: Int_Range
	if a.has_lo && b.has_hi {
		lo := i128(a.lo) - i128(b.hi)
		if lo >= i128(min(i64)) && lo <= i128(max(i64)) {
			out.has_lo = true
			out.lo = i64(lo)
		}
	}
	if a.has_hi && b.has_lo {
		hi := i128(a.hi) - i128(b.lo)
		if hi >= i128(min(i64)) && hi <= i128(max(i64)) {
			out.has_hi = true
			out.hi = i64(hi)
		}
	}
	if out.has_lo && out.has_hi && out.lo > out.hi {
		return IR_TOP
	}
	return out
}

ir_mul :: proc(a, b: Int_Range) -> Int_Range {
	if !ir_is_i64(a) || !ir_is_i64(b) {
		return IR_TOP
	}
	p0 := i128(a.lo) * i128(b.lo)
	p1 := i128(a.lo) * i128(b.hi)
	p2 := i128(a.hi) * i128(b.lo)
	p3 := i128(a.hi) * i128(b.hi)
	lo := min(min(p0, p1), min(p2, p3))
	hi := max(max(p0, p1), max(p2, p3))
	if lo >= i128(min(i64)) && hi <= i128(max(i64)) {
		return ir_bounded(i64(lo), i64(hi))
	}
	return IR_TOP
}

ir_neg :: proc(a: Int_Range) -> Int_Range {
	if ir_is_i64(a) && a.lo > min(i64) {
		return ir_bounded(-a.hi, -a.lo)
	}
	return IR_TOP
}

ir_abs :: proc(a: Int_Range) -> Int_Range {
	if ir_is_i64(a) && a.lo > min(i64) {
		if a.lo >= 0 {
			return a
		}
		if a.hi <= 0 {
			return ir_bounded(-a.hi, -a.lo)
		}
		return ir_bounded(0, max(-a.lo, a.hi))
	}
	return Int_Range{has_lo = true, lo = 0}
}

ir_mod :: proc(a, b: Int_Range) -> Int_Range {
	if ir_is_i64(b) && b.lo > 0 {
		hi := b.hi - 1
		if ir_is_i64(a) && a.lo >= 0 && a.hi < hi {
			hi = a.hi
		}
		return ir_bounded(0, hi)
	}
	if ir_is_i64(b) && b.hi < 0 {
		return ir_bounded(b.lo + 1, 0)
	}
	return IR_TOP
}

ir_floordiv :: proc(a, b: Int_Range) -> Int_Range {
	if !ir_is_i64(a) || !ir_is_i64(b) {
		return IR_TOP
	}
	if b.lo > 0 {
		lo := ir_py_fdiv(a.lo, b.lo if a.lo < 0 else b.hi)
		hi := ir_py_fdiv(a.hi, b.hi if a.hi < 0 else b.lo)
		return ir_bounded(lo, hi)
	}
	if b.hi < 0 && (b.hi < -1 || a.lo > min(i64)) {
		q0 := ir_py_fdiv(a.lo, b.lo)
		q1 := ir_py_fdiv(a.lo, b.hi)
		q2 := ir_py_fdiv(a.hi, b.lo)
		q3 := ir_py_fdiv(a.hi, b.hi)
		return ir_bounded(min(min(q0, q1), min(q2, q3)), max(max(q0, q1), max(q2, q3)))
	}
	return IR_TOP
}

ir_bitand :: proc(a, b: Int_Range) -> Int_Range {
	if ir_is_i64(b) && b.lo >= 0 {
		hi := b.hi
		if ir_is_i64(a) && a.lo >= 0 && a.hi < hi {
			hi = a.hi
		}
		return ir_bounded(0, hi)
	}
	if ir_is_i64(a) && a.lo >= 0 {
		return ir_bounded(0, a.hi)
	}
	if ir_is_i64(a) && ir_is_i64(b) {
		return ir_bounded(min(i64), max(i64))
	}
	return IR_TOP
}

ir_bitor :: proc(a, b: Int_Range) -> Int_Range {
	if !ir_is_i64(a) || !ir_is_i64(b) {
		return IR_TOP
	}
	if a.lo >= 0 && b.lo >= 0 {
		return ir_bounded(max(a.lo, b.lo), ir_bit_ceil_mask(u64(a.hi) | u64(b.hi)))
	}
	return ir_bounded(min(i64), max(i64))
}

ir_bitxor :: proc(a, b: Int_Range) -> Int_Range {
	if !ir_is_i64(a) || !ir_is_i64(b) {
		return IR_TOP
	}
	if a.lo >= 0 && b.lo >= 0 {
		return ir_bounded(0, ir_bit_ceil_mask(u64(a.hi) | u64(b.hi)))
	}
	return ir_bounded(min(i64), max(i64))
}

ir_invert :: proc(a: Int_Range) -> Int_Range {
	if ir_is_i64(a) {
		return ir_bounded(~a.hi, ~a.lo)
	}
	return IR_TOP
}

ir_shr :: proc(a, b: Int_Range) -> Int_Range {
	if !ir_is_i64(a) || !ir_is_i64(b) || b.lo < 0 {
		return IR_TOP
	}
	s_lo := u64(min(b.lo, 63))
	s_hi := u64(min(b.hi, 63))
	lo := a.lo >> (s_lo if a.lo < 0 else s_hi)
	hi := a.hi >> (s_hi if a.hi < 0 else s_lo)
	return ir_bounded(lo, hi)
}

ir_shl :: proc(a, b: Int_Range) -> Int_Range {
	if !ir_is_i64(a) || !ir_is_i64(b) || b.lo < 0 || b.hi > 62 {
		return IR_TOP
	}
	lo := i128(a.lo) << u64(b.hi if a.lo < 0 else b.lo)
	hi := i128(a.hi) << u64(b.hi if a.hi >= 0 else b.lo)
	if lo >= i128(min(i64)) && hi <= i128(max(i64)) {
		return ir_bounded(i64(lo), i64(hi))
	}
	return IR_TOP
}

ir_binop :: proc(op: Op, a, b: Int_Range) -> Int_Range {
	#partial switch op {
	case .Add:
		return ir_add(a, b)
	case .Sub:
		return ir_sub(a, b)
	case .Mul:
		return ir_mul(a, b)
	case .Floor_Div:
		return ir_floordiv(a, b)
	case .Mod:
		return ir_mod(a, b)
	case .Bit_And:
		return ir_bitand(a, b)
	case .Bit_Or:
		return ir_bitor(a, b)
	case .Bit_Xor:
		return ir_bitxor(a, b)
	case .Shr:
		return ir_shr(a, b)
	case .Shl:
		return ir_shl(a, b)
	}
	return IR_TOP
}

// --- Abstract environment and fixpoint engine ---

IR_Env :: struct {
	vars:      map[u32]Int_Range,
	reachable: bool,
}

IR_Loop_Acc :: struct {
	has_break:    bool,
	break_env:    IR_Env,
	has_continue: bool,
	cont_env:     IR_Env,
}

IR_State :: struct {
	in_func:     bool,
	record:      bool,
	has_ret:     bool,
	ret_range:   Int_Range,
	loops:       [dynamic]IR_Loop_Acc,
}

ir_env_new :: proc(reachable := true) -> IR_Env {
	return IR_Env{
		vars      = make(map[u32]Int_Range, 16, context.temp_allocator),
		reachable = reachable,
	}
}

ir_env_clone :: proc(e: IR_Env) -> IR_Env {
	out := ir_env_new(e.reachable)
	for k, v in e.vars {
		out.vars[k] = v
	}
	return out
}

ir_env_get :: proc(e: ^IR_Env, sym: u32) -> Int_Range {
	if r, ok := e.vars[sym]; ok {
		return r
	}
	return IR_TOP
}

ir_env_set :: proc(e: ^IR_Env, sym: u32, r: Int_Range) {
	if !r.has_lo && !r.has_hi {
		delete_key(&e.vars, sym)
	} else {
		e.vars[sym] = r
	}
}

ir_env_join :: proc(a, b: IR_Env) -> IR_Env {
	if !a.reachable {
		return ir_env_clone(b)
	}
	if !b.reachable {
		return ir_env_clone(a)
	}
	out := ir_env_new(true)
	for k, va in a.vars {
		if vb, ok := b.vars[k]; ok {
			j := ir_join(va, vb)
			if j.has_lo || j.has_hi {
				out.vars[k] = j
			}
		}
	}
	return out
}

ir_env_subset :: proc(a, b: IR_Env) -> bool {
	if !a.reachable {
		return true
	}
	if !b.reachable {
		return false
	}
	for k, vb in b.vars {
		va, ok := a.vars[k]
		if !ok {
			return false
		}
		if !ir_subset(va, vb) {
			return false
		}
	}
	return true
}

ir_env_drop_globals :: proc(e: ^IR_Env) {
	to_del := make([dynamic]u32, 0, 8, context.temp_allocator)
	for k in e.vars {
		if symbols[k].kind == .Global {
			append(&to_del, k)
		}
	}
	for k in to_del {
		delete_key(&e.vars, k)
	}
}

ir_trackable :: proc(sym: u32, in_func: bool) -> bool {
	if sym == 0 || int(sym) >= len(symbols) {
		return false
	}
	s := symbols[sym]
	if types[s.type].kind != .Int || s.walrus {
		return false
	}
	if s.kind == .Local || s.kind == .Param || s.kind == .Comp_Var {
		return true
	}
	if !in_func && s.kind == .Global && (s.glob & GLOB_WRITE) == 0 {
		return true
	}
	return false
}

ir_collect_thresholds_expr :: proc(id: u32, out: ^[dynamic]i64, depth := 0) {
	if id == 0 || depth > 200 {
		return
	}
	n := nodes[id]
	#partial switch n.kind {
	case .Int_Lit:
		if .Big_Lit not_in n.flags {
			v := node_i64(n)
			append(out, v)
			if v > min(i64) {
				append(out, -v)
			}
		}
	case .Unary:
		if n.op == .Neg && nodes[n.a].kind == .Int_Lit && (.Big_Lit not_in nodes[n.a].flags) {
			v := node_i64(nodes[n.a])
			if v > min(i64) {
				append(out, -v)
				append(out, v)
			}
		} else {
			ir_collect_thresholds_expr(n.a, out, depth + 1)
		}
	case .Binary:
		ir_collect_thresholds_expr(n.a, out, depth + 1)
		ir_collect_thresholds_expr(n.b, out, depth + 1)
	case .Compare:
		ir_collect_thresholds_expr(n.a, out, depth + 1)
		pairs := list_get(n.b)
		for k := 1; k < len(pairs); k += 2 {
			ir_collect_thresholds_expr(pairs[k], out, depth + 1)
		}
	case .Bool_Op:
		ir_collect_thresholds_expr(n.a, out, depth + 1)
		ir_collect_thresholds_expr(n.b, out, depth + 1)
	case .If_Exp:
		ir_collect_thresholds_expr(n.a, out, depth + 1)
		ir_collect_thresholds_expr(n.b, out, depth + 1)
		ir_collect_thresholds_expr(n.c, out, depth + 1)
	case .Call:
		for a in list_get(n.b) {
			ir_collect_thresholds_expr(a, out, depth + 1)
		}
	}
}

ir_collect_thresholds_block :: proc(stmts: []u32, out: ^[dynamic]i64) {
	for sid in stmts {
		n := nodes[sid]
		#partial switch n.kind {
		case .Assign:
			ir_collect_thresholds_expr(n.b, out)
		case .Ann_Assign:
			ir_collect_thresholds_expr(n.c, out)
		case .Aug_Assign:
			ir_collect_thresholds_expr(n.b, out)
		case .If:
			ir_collect_thresholds_expr(n.a, out)
			ir_collect_thresholds_block(list_get(n.b), out)
			if n.c != 0 {
				ir_collect_thresholds_block(list_get(n.c), out)
			}
		case .While:
			ir_collect_thresholds_expr(n.a, out)
			ir_collect_thresholds_block(list_get(n.b), out)
		case .For:
			ir_collect_thresholds_expr(n.b, out)
			ir_collect_thresholds_block(list_get(n.c), out)
		case .Expr_Stmt:
			ir_collect_thresholds_expr(n.a, out)
		case .Return:
			ir_collect_thresholds_expr(n.a, out)
		}
	}
}

ir_widen_range :: proc(prev, next: Int_Range, thresholds: []i64, hard: bool) -> Int_Range {
	out: Int_Range
	if prev.has_lo && next.has_lo {
		if next.lo >= prev.lo {
			out.has_lo = true
			out.lo = prev.lo
		} else if !hard {
			best: i64 = min(i64)
			found := false
			for t in thresholds {
				if t <= next.lo && (!found || t > best) {
					best = t
					found = true
				}
			}
			if found {
				out.has_lo = true
				out.lo = best
			}
		}
	}
	if prev.has_hi && next.has_hi {
		if next.hi <= prev.hi {
			out.has_hi = true
			out.hi = prev.hi
		} else if !hard {
			best: i64 = max(i64)
			found := false
			for t in thresholds {
				if t >= next.hi && (!found || t < best) {
					best = t
					found = true
				}
			}
			if found {
				out.has_hi = true
				out.hi = best
			}
		}
	}
	return out
}

ir_env_widen :: proc(prev, next: IR_Env, thresholds: []i64, hard: bool) -> IR_Env {
	if !prev.reachable {
		return ir_env_clone(next)
	}
	if !next.reachable {
		return ir_env_clone(prev)
	}
	out := ir_env_new(true)
	for k, vp in prev.vars {
		if vn, ok := next.vars[k]; ok {
			w := ir_widen_range(vp, vn, thresholds, hard)
			if w.has_lo || w.has_hi {
				out.vars[k] = w
			}
		}
	}
	return out
}

ir_record :: proc(st: ^IR_State, id: u32, r: Int_Range) {
	if st.record && int(id) < len(ir_node_range) {
		ir_node_range[id] = r
	}
}

ir_eval_expr :: proc(st: ^IR_State, env: ^IR_Env, id: u32, depth := 0) -> Int_Range {
	if id == 0 || depth > 200 {
		return IR_TOP
	}
	n := nodes[id]
	if .Rt_Error in n.flags {
		return IR_TOP
	}
	r := IR_TOP
	#partial switch n.kind {
	case .Int_Lit:
		if .Big_Lit not_in n.flags {
			r = ir_const(node_i64(n))
		}
	case .Bool_Lit:
		r = ir_const(1 if n.a != 0 else 0)
	case .Name:
		if types[n.type].kind == .Bool {
			r = ir_bounded(0, 1)
		} else if ir_trackable(n.b, st.in_func) {
			r = ir_env_get(env, n.b)
		}
	case .Unary:
		ar := ir_eval_expr(st, env, n.a, depth + 1)
		at := types[nodes[n.a].type].kind
		if at == .Int || at == .Bool {
			#partial switch n.op {
			case .Neg:
				r = ir_neg(ar)
			case .Pos:
				r = ar
			case .Invert:
				r = ir_invert(ar)
			case .Not:
				r = ir_bounded(0, 1)
			}
		}
	case .Binary:
		lr := ir_eval_expr(st, env, n.a, depth + 1)
		rr := ir_eval_expr(st, env, n.b, depth + 1)
		lt := types[nodes[n.a].type].kind
		rt := types[nodes[n.b].type].kind
		if (lt == .Int || lt == .Bool) && (rt == .Int || rt == .Bool) && types[n.type].kind == .Int {
			r = ir_binop(n.op, lr, rr)
		} else if lt == .Value || rt == .Value || lt == .Instance || rt == .Instance {
			if !st.in_func {
				ir_env_drop_globals(env)
			}
		}
	case .Compare:
		_ = ir_eval_expr(st, env, n.a, depth + 1)
		pairs := list_get(n.b)
		for k := 1; k < len(pairs); k += 2 {
			_ = ir_eval_expr(st, env, pairs[k], depth + 1)
		}
		r = ir_bounded(0, 1)
	case .Bool_Op:
		ar := ir_eval_expr(st, env, n.a, depth + 1)
		br := ir_eval_expr(st, env, n.b, depth + 1)
		if types[n.type].kind == .Bool {
			r = ir_bounded(0, 1)
		} else if types[n.type].kind == .Int {
			r = ir_join(ar, br)
		}
	case .If_Exp:
		_ = ir_eval_expr(st, env, n.a, depth + 1)
		t_env := ir_env_clone(env^)
		f_env := ir_env_clone(env^)
		ir_narrow_cond(st, &t_env, n.a, true)
		ir_narrow_cond(st, &f_env, n.a, false)
		br := ir_eval_expr(st, &t_env, n.b, depth + 1)
		cr := ir_eval_expr(st, &f_env, n.c, depth + 1)
		if types[n.type].kind == .Int {
			if !t_env.reachable {
				r = cr
			} else if !f_env.reachable {
				r = br
			} else {
				r = ir_join(br, cr)
			}
		} else if types[n.type].kind == .Bool {
			r = ir_bounded(0, 1)
		}
		if !st.in_func {
			env^ = ir_env_join(t_env, f_env)
		}
	case .Call:
		args := list_get(n.b)
		if n.builtin == .Len && len(args) == 1 {
			_ = ir_eval_expr(st, env, args[0], depth + 1)
			ak := types[nodes[args[0]].type].kind
			if ak == .List || ak == .Tuple || ak == .Dict {
				r = ir_bounded(0, IR_MAX_ELEMS)
			} else if ak == .Str {
				r = ir_bounded(0, max(i64) / 2)
			} else {
				if !st.in_func {
					ir_env_drop_globals(env)
				}
				r = ir_bounded(0, max(i64))
			}
		} else if n.builtin == .Abs && len(args) == 1 {
			ar := ir_eval_expr(st, env, args[0], depth + 1)
			ak := types[nodes[args[0]].type].kind
			if ak == .Int || ak == .Bool {
				r = ir_abs(ar)
			} else if !st.in_func {
				ir_env_drop_globals(env)
			}
		} else if n.builtin == .Ord && len(args) == 1 {
			_ = ir_eval_expr(st, env, args[0], depth + 1)
			r = ir_bounded(0, 0x10FFFF)
		} else if (n.builtin == .Min || n.builtin == .Max) && len(args) >= 2 && n.c == 0 && types[n.type].kind == .Int {
			acc := ir_eval_expr(st, env, args[0], depth + 1)
			for k in 1 ..< len(args) {
				ar := ir_eval_expr(st, env, args[k], depth + 1)
				if ir_is_i64(acc) && ir_is_i64(ar) {
					if n.builtin == .Min {
						acc = ir_bounded(min(acc.lo, ar.lo), min(acc.hi, ar.hi))
					} else {
						acc = ir_bounded(max(acc.lo, ar.lo), max(acc.hi, ar.hi))
					}
				} else {
					acc = IR_TOP
				}
			}
			r = acc
		} else if n.builtin == .Int && len(args) == 1 {
			ar := ir_eval_expr(st, env, args[0], depth + 1)
			ak := types[nodes[args[0]].type].kind
			if ak == .Int || ak == .Bool {
				r = ar
			} else if !st.in_func {
				ir_env_drop_globals(env)
			}
		} else if n.builtin == .Bool && len(args) == 1 {
			_ = ir_eval_expr(st, env, args[0], depth + 1)
			r = ir_bounded(0, 1)
		} else {
			if n.builtin == .None && n.d == 0 {
				for a in args {
					_ = ir_eval_expr(st, env, a, depth + 1)
				}
				callee := nodes[n.a]
				if callee.kind == .Name && callee.b != 0 && types[n.type].kind == .Int {
					if rr, ok := ir_func_ret[callee.b]; ok {
						r = rr
					}
				}
			} else {
				if n.a != 0 && nodes[n.a].kind == .Attribute {
					_ = ir_eval_expr(st, env, nodes[n.a].a, depth + 1)
				}
				for a in args {
					_ = ir_eval_expr(st, env, a, depth + 1)
				}
			}
			// A call may mutate any global variable; only pure list.append is excluded.
			if !st.in_func {
				is_pure_list_append := n.builtin == .None && Method(n.d) == .List_Append && len(args) == 1
				if !is_pure_list_append {
					ir_env_drop_globals(env)
				}
			}
		}
	case .Subscript:
		_ = ir_eval_expr(st, env, n.a, depth + 1)
		if nodes[n.b].kind == .Slice {
			sl := nodes[n.b]
			_ = ir_eval_expr(st, env, sl.a, depth + 1)
			_ = ir_eval_expr(st, env, sl.b, depth + 1)
			_ = ir_eval_expr(st, env, sl.c, depth + 1)
		} else {
			_ = ir_eval_expr(st, env, n.b, depth + 1)
		}
		if types[n.type].kind == .Bool {
			r = ir_bounded(0, 1)
		}
	case .List_Display, .Tuple_Display, .Set_Display:
		for item in list_get(n.a) {
			_ = ir_eval_expr(st, env, item, depth + 1)
		}
	case .Dict_Display:
		items := list_get(n.a)
		for item in items {
			_ = ir_eval_expr(st, env, item, depth + 1)
		}
	case .Attribute:
		_ = ir_eval_expr(st, env, n.a, depth + 1)
	case .Slice:
		_ = ir_eval_expr(st, env, n.a, depth + 1)
		_ = ir_eval_expr(st, env, n.b, depth + 1)
		_ = ir_eval_expr(st, env, n.c, depth + 1)
	case .Walrus:
		_ = ir_eval_expr(st, env, n.b, depth + 1)
	}
	ir_record(st, id, r)
	return r
}

ir_narrow_cmp_pair :: proc(st: ^IR_State, env: ^IR_Env, op: Op, lhs_id, rhs_id: u32, truth: bool) {
	lk := types[nodes[lhs_id].type].kind
	rk := types[nodes[rhs_id].type].kind
	if (lk != .Int && lk != .Bool) || (rk != .Int && rk != .Bool) {
		return
	}
	eff := op
	if !truth {
		#partial switch op {
		case .Lt:
			eff = .Ge
		case .Le:
			eff = .Gt
		case .Gt:
			eff = .Le
		case .Ge:
			eff = .Lt
		case .Eq:
			eff = .Ne
		case .Ne:
			eff = .Eq
		case:
			return
		}
	}
	// Peek ranges without recording
	peek := IR_State{in_func = st.in_func, record = false}
	tmp_env := ir_env_clone(env^)
	lr := ir_eval_expr(&peek, &tmp_env, lhs_id)
	rr := ir_eval_expr(&peek, &tmp_env, rhs_id)

	apply_bound :: proc(env: ^IR_Env, sym: u32, op: Op, other: Int_Range) {
		cur := ir_env_get(env, sym)
		bound := IR_TOP
		#partial switch op {
		case .Lt:
			if other.has_hi && other.hi > min(i64) {
				bound = Int_Range{has_hi = true, hi = other.hi - 1}
			}
		case .Le:
			if other.has_hi {
				bound = Int_Range{has_hi = true, hi = other.hi}
			}
		case .Gt:
			if other.has_lo && other.lo < max(i64) {
				bound = Int_Range{has_lo = true, lo = other.lo + 1}
			}
		case .Ge:
			if other.has_lo {
				bound = Int_Range{has_lo = true, lo = other.lo}
			}
		case .Eq:
			bound = other
		}
		if bound.has_lo || bound.has_hi {
			m, ok := ir_meet(cur, bound)
			if !ok {
				env.reachable = false
			} else {
				ir_env_set(env, sym, m)
			}
		}
	}

	flip_op :: proc(op: Op) -> Op {
		#partial switch op {
		case .Lt:
			return .Gt
		case .Le:
			return .Ge
		case .Gt:
			return .Lt
		case .Ge:
			return .Le
		}
		return op
	}

	ln := nodes[lhs_id]
	rn := nodes[rhs_id]
	if ln.kind == .Name && ir_trackable(ln.b, st.in_func) {
		apply_bound(env, ln.b, eff, rr)
	}
	if rn.kind == .Name && ir_trackable(rn.b, st.in_func) {
		apply_bound(env, rn.b, flip_op(eff), lr)
	}
	// Pattern: `x * x <= N` or `x * x < N` where x >= 0 and N has upper bound >= 0
	if ln.kind == .Binary && ln.op == .Mul {
		la := nodes[ln.a]
		lb := nodes[ln.b]
		if la.kind == .Name && lb.kind == .Name && la.b == lb.b && ir_trackable(la.b, st.in_func) {
			cur := ir_env_get(env, la.b)
			if cur.has_lo && cur.lo >= 0 && rr.has_hi {
				if eff == .Le && rr.hi >= 0 {
					m, ok := ir_meet(cur, Int_Range{has_hi = true, hi = ir_isqrt(rr.hi)})
					if !ok {
						env.reachable = false
					} else {
						ir_env_set(env, la.b, m)
					}
				} else if eff == .Lt && rr.hi > 0 {
					m, ok := ir_meet(cur, Int_Range{has_hi = true, hi = ir_isqrt(rr.hi - 1)})
					if !ok {
						env.reachable = false
					} else {
						ir_env_set(env, la.b, m)
					}
				}
			}
		}
	}
}

ir_narrow_cond :: proc(st: ^IR_State, env: ^IR_Env, cond_id: u32, truth: bool, depth := 0) {
	if cond_id == 0 || !env.reachable || depth > 200 {
		return
	}
	n := nodes[cond_id]
	if .Rt_Error in n.flags {
		return
	}
	#partial switch n.kind {
	case .Unary:
		if n.op == .Not {
			ir_narrow_cond(st, env, n.a, !truth, depth + 1)
		}
	case .Bool_Op:
		if (n.op == .And && truth) || (n.op == .Or && !truth) {
			ir_narrow_cond(st, env, n.a, truth, depth + 1)
			ir_narrow_cond(st, env, n.b, truth, depth + 1)
		}
	case .Compare:
		pairs := list_get(n.b)
		count := len(pairs) / 2
		if count == 1 {
			ir_narrow_cmp_pair(st, env, Op(pairs[0]), n.a, pairs[1], truth)
		} else if truth {
			// Chained comparison `a op1 b op2 c`: when true, every pair holds
			lhs := n.a
			for k in 0 ..< count {
				rhs := pairs[2 * k + 1]
				ir_narrow_cmp_pair(st, env, Op(pairs[2 * k]), lhs, rhs, true)
				lhs = rhs
			}
		}
	}
}

ir_range_item :: proc(st: ^IR_State, env: ^IR_Env, call: Node) -> Int_Range {
	args := list_get(call.b)
	start := ir_const(0)
	stop := IR_TOP
	step := ir_const(1)
	switch len(args) {
	case 1:
		stop = ir_eval_expr(st, env, args[0])
	case 2:
		start = ir_eval_expr(st, env, args[0])
		stop = ir_eval_expr(st, env, args[1])
	case 3:
		start = ir_eval_expr(st, env, args[0])
		stop = ir_eval_expr(st, env, args[1])
		step = ir_eval_expr(st, env, args[2])
	}
	if ir_is_i64(step) && step.lo > 0 {
		if start.has_lo && stop.has_hi && stop.hi > min(i64) && start.lo <= stop.hi - 1 {
			return ir_bounded(start.lo, stop.hi - 1)
		}
		if start.has_lo {
			return Int_Range{has_lo = true, lo = start.lo}
		}
	} else if ir_is_i64(step) && step.hi < 0 {
		if stop.has_lo && start.has_hi && stop.lo < max(i64) && stop.lo + 1 <= start.hi {
			return ir_bounded(stop.lo + 1, start.hi)
		}
		if start.has_hi {
			return Int_Range{has_hi = true, hi = start.hi}
		}
	}
	return IR_TOP
}

ir_store_target :: proc(st: ^IR_State, env: ^IR_Env, target: u32, r: Int_Range) {
	tn := nodes[target]
	#partial switch tn.kind {
	case .Name:
		if ir_trackable(tn.b, st.in_func) {
			ir_env_set(env, tn.b, r)
		}
	case .Subscript:
		_ = ir_eval_expr(st, env, tn.a)
		if nodes[tn.b].kind == .Slice {
			sl := nodes[tn.b]
			_ = ir_eval_expr(st, env, sl.a)
			_ = ir_eval_expr(st, env, sl.b)
			_ = ir_eval_expr(st, env, sl.c)
		} else {
			_ = ir_eval_expr(st, env, tn.b)
		}
	case .Attribute:
		_ = ir_eval_expr(st, env, tn.a)
	}
}

ir_invalidate_assigned :: proc(stmts: []u32, env: ^IR_Env) {
	for sid in stmts {
		n := nodes[sid]
		#partial switch n.kind {
		case .Assign:
			if nodes[n.a].kind == .Name {
				delete_key(&env.vars, nodes[n.a].b)
			}
			if n.c != 0 {
				for t in list_get(n.c) {
					if nodes[t].kind == .Name {
						delete_key(&env.vars, nodes[t].b)
					}
				}
			}
		case .Ann_Assign:
			if nodes[n.a].kind == .Name {
				delete_key(&env.vars, nodes[n.a].b)
			}
		case .Aug_Assign:
			if nodes[n.a].kind == .Name {
				delete_key(&env.vars, nodes[n.a].b)
			}
		case .Del:
			for t in list_get(n.a) {
				if nodes[t].kind == .Name {
					delete_key(&env.vars, nodes[t].b)
				}
			}
		case .For:
			if nodes[n.a].kind == .Name {
				delete_key(&env.vars, nodes[n.a].b)
			}
			ir_invalidate_assigned(list_get(n.c), env)
		case .While:
			ir_invalidate_assigned(list_get(n.b), env)
		case .If:
			ir_invalidate_assigned(list_get(n.b), env)
			if n.c != 0 {
				ir_invalidate_assigned(list_get(n.c), env)
			}
		case .Try:
			ir_invalidate_assigned(list_get(n.a), env)
			if n.b != 0 {
				for h in list_get(n.b) {
					ir_invalidate_assigned(list_get(nodes[h].c), env)
				}
			}
			if n.c != 0 {
				ir_invalidate_assigned(list_get(n.c), env)
			}
			if n.d != 0 {
				ir_invalidate_assigned(list_get(n.d), env)
			}
		}
	}
}

ir_default_thresholds :: proc(out: ^[dynamic]i64) {
	base := [?]i64{
		-(i64(1) << 60), -(i64(1) << 45), -(i64(1) << 30), -(i64(1) << 16),
		0,
		i64(1) << 16, i64(1) << 30, i64(1) << 45, IR_MAX_ELEMS, i64(1) << 60,
	}
	for v in base {
		append(out, v)
	}
}

ir_analyze_while :: proc(st: ^IR_State, env: ^IR_Env, n: Node) {
	body := list_get(n.b)
	thresholds := make([dynamic]i64, 0, 24, context.temp_allocator)
	ir_default_thresholds(&thresholds)
	ir_collect_thresholds_expr(n.a, &thresholds)
	ir_collect_thresholds_block(body, &thresholds)

	entry := ir_env_clone(env^)
	header := ir_env_clone(entry)

	// Solve loop header post-fixpoint without recording
	saved_rec := st.record
	st.record = false
	for iter in 0 ..< 8 {
		cond_env := ir_env_clone(header)
		_ = ir_eval_expr(st, &cond_env, n.a)
		body_env := ir_env_clone(cond_env)
		ir_narrow_cond(st, &body_env, n.a, true)
		append(&st.loops, IR_Loop_Acc{break_env = ir_env_new(false), cont_env = ir_env_new(false)})
		ir_analyze_block(st, &body_env, body)
		acc := pop(&st.loops)
		back := ir_env_join(body_env, acc.cont_env)
		joined := ir_env_join(entry, back)
		if ir_env_subset(joined, header) {
			// Narrow once: joined is still a proven post-fixpoint
			header = joined
			break
		}
		if iter < 2 {
			header = joined
		} else if iter < 5 {
			header = ir_env_widen(header, joined, thresholds[:], false)
		} else {
			header = ir_env_widen(header, joined, thresholds[:], true)
		}
	}
	st.record = saved_rec

	// Final pass with proven post-fixpoint header (records node ranges if st.record is true)
	cond_env := ir_env_clone(header)
	_ = ir_eval_expr(st, &cond_env, n.a)
	body_env := ir_env_clone(cond_env)
	ir_narrow_cond(st, &body_env, n.a, true)
	exit_env := ir_env_clone(cond_env)
	ir_narrow_cond(st, &exit_env, n.a, false)

	append(&st.loops, IR_Loop_Acc{break_env = ir_env_new(false), cont_env = ir_env_new(false)})
	ir_analyze_block(st, &body_env, body)
	acc := pop(&st.loops)
	env^ = ir_env_join(exit_env, acc.break_env)
}

ir_analyze_for :: proc(st: ^IR_State, env: ^IR_Env, n: Node) {
	body := list_get(n.c)
	it := nodes[n.b]
	item_range := IR_TOP
	if it.kind == .Call && it.builtin == .Range {
		item_range = ir_range_item(st, env, it)
	} else {
		_ = ir_eval_expr(st, env, n.b)
	}
	target_sym := u32(0)
	if nodes[n.a].kind == .Name && ir_trackable(nodes[n.a].b, st.in_func) {
		target_sym = nodes[n.a].b
	}

	thresholds := make([dynamic]i64, 0, 24, context.temp_allocator)
	ir_default_thresholds(&thresholds)
	ir_collect_thresholds_block(body, &thresholds)

	entry := ir_env_clone(env^)
	header := ir_env_clone(entry)
	if target_sym != 0 {
		ir_env_set(&header, target_sym, item_range)
	}

	saved_rec := st.record
	st.record = false
	for iter in 0 ..< 8 {
		body_env := ir_env_clone(header)
		if target_sym != 0 {
			ir_env_set(&body_env, target_sym, item_range)
		}
		append(&st.loops, IR_Loop_Acc{break_env = ir_env_new(false), cont_env = ir_env_new(false)})
		ir_analyze_block(st, &body_env, body)
		acc := pop(&st.loops)
		back := ir_env_join(body_env, acc.cont_env)
		joined := ir_env_join(entry, back)
		if target_sym != 0 {
			ir_env_set(&joined, target_sym, item_range)
		}
		if ir_env_subset(joined, header) {
			header = joined
			break
		}
		if iter < 2 {
			header = joined
		} else if iter < 5 {
			header = ir_env_widen(header, joined, thresholds[:], false)
		} else {
			header = ir_env_widen(header, joined, thresholds[:], true)
		}
		if target_sym != 0 {
			ir_env_set(&header, target_sym, item_range)
		}
	}
	st.record = saved_rec

	body_env := ir_env_clone(header)
	if target_sym != 0 {
		ir_env_set(&body_env, target_sym, item_range)
	}
	append(&st.loops, IR_Loop_Acc{break_env = ir_env_new(false), cont_env = ir_env_new(false)})
	ir_analyze_block(st, &body_env, body)
	acc := pop(&st.loops)
	// Loop may execute 0 times (entry), complete normally (back), or break (acc.break_env)
	normal_exit := ir_env_join(entry, ir_env_join(body_env, acc.cont_env))
	env^ = ir_env_join(normal_exit, acc.break_env)
}

ir_analyze_stmt :: proc(st: ^IR_State, env: ^IR_Env, id: u32) {
	if !env.reachable {
		return
	}
	n := nodes[id]
	if .Rt_Error in n.flags {
		return
	}
	#partial switch n.kind {
	case .Expr_Stmt:
		_ = ir_eval_expr(st, env, n.a)
	case .Assign:
		r := ir_eval_expr(st, env, n.b)
		ir_store_target(st, env, n.a, r)
		if n.c != 0 {
			for t in list_get(n.c) {
				ir_store_target(st, env, t, r)
			}
		}
	case .Ann_Assign:
		if n.c != 0 {
			r := ir_eval_expr(st, env, n.c)
			ir_store_target(st, env, n.a, r)
		}
	case .Aug_Assign:
		tn := nodes[n.a]
		if tn.kind == .Name {
			cur := ir_env_get(env, tn.b) if ir_trackable(tn.b, st.in_func) else IR_TOP
			ir_record(st, n.a, cur)
			vr := ir_eval_expr(st, env, n.b)
			if ir_trackable(tn.b, st.in_func) && (types[nodes[n.b].type].kind == .Int || types[nodes[n.b].type].kind == .Bool) && types[n.type].kind == .Int {
				res := ir_binop(n.op, cur, vr)
				ir_record(st, id, res)
				ir_env_set(env, tn.b, res)
			} else if ir_trackable(tn.b, st.in_func) {
				ir_env_set(env, tn.b, IR_TOP)
			}
		} else {
			_ = ir_eval_expr(st, env, n.a)
			_ = ir_eval_expr(st, env, n.b)
		}
	case .Del:
		for t in list_get(n.a) {
			if nodes[t].kind == .Name {
				delete_key(&env.vars, nodes[t].b)
			} else {
				_ = ir_eval_expr(st, env, t)
			}
		}
	case .If:
		_ = ir_eval_expr(st, env, n.a)
		t_env := ir_env_clone(env^)
		f_env := ir_env_clone(env^)
		ir_narrow_cond(st, &t_env, n.a, true)
		ir_narrow_cond(st, &f_env, n.a, false)
		ir_analyze_block(st, &t_env, list_get(n.b))
		if n.c != 0 {
			ir_analyze_block(st, &f_env, list_get(n.c))
		}
		env^ = ir_env_join(t_env, f_env)
	case .While:
		ir_analyze_while(st, env, n)
	case .For:
		ir_analyze_for(st, env, n)
	case .Break:
		if len(st.loops) > 0 {
			top := &st.loops[len(st.loops) - 1]
			top.break_env = ir_env_join(top.break_env, env^)
			top.has_break = true
		}
		env.reachable = false
	case .Continue:
		if len(st.loops) > 0 {
			top := &st.loops[len(st.loops) - 1]
			top.cont_env = ir_env_join(top.cont_env, env^)
			top.has_continue = true
		}
		env.reachable = false
	case .Return:
		if n.a != 0 {
			rr := ir_eval_expr(st, env, n.a)
			if st.has_ret {
				st.ret_range = ir_join(st.ret_range, rr)
			} else {
				st.ret_range = rr
				st.has_ret = true
			}
		}
		env.reachable = false
	case .Raise:
		_ = ir_eval_expr(st, env, n.a)
		_ = ir_eval_expr(st, env, n.b)
		env.reachable = false
	case .Assert:
		_ = ir_eval_expr(st, env, n.a)
		_ = ir_eval_expr(st, env, n.b)
		ir_narrow_cond(st, env, n.a, true)
	case .Try:
		// Conservative on try/except/finally: invalidate every variable assigned anywhere inside
		ir_invalidate_assigned([]u32{id}, env)
		if !st.in_func {
			ir_env_drop_globals(env)
		}
	case .Class_Def:
		if !st.in_func {
			ir_env_drop_globals(env)
		}
	case .Pass, .Import, .Import_From, .Func_Def:
	}
}

ir_analyze_block :: proc(st: ^IR_State, env: ^IR_Env, stmts: []u32) {
	for s in stmts {
		if !env.reachable {
			break
		}
		ir_analyze_stmt(st, env, s)
	}
}

ir_analyze_func :: proc(fn: u32, record: bool) -> Int_Range {
	if .Generator in nodes[fn].flags {
		return IR_TOP
	}
	st := IR_State{
		in_func = true,
		record  = record,
		loops   = make([dynamic]IR_Loop_Acc, 0, 4, context.temp_allocator),
	}
	env := ir_env_new(true)
	ir_analyze_block(&st, &env, list_get(nodes[fn].c))
	if st.has_ret {
		return st.ret_range
	}
	return IR_TOP
}

Ir_Pass1_Ctx :: struct {
	insts:   []int,
	results: []Int_Range,
}

ir_pass1_worker :: proc(worker_id: int, start: int, end: int, user_data: rawptr) {
	_ = worker_id
	ctx := (^Ir_Pass1_Ctx)(user_data)
	for i in start ..< end {
		inst := ck_insts[ctx.insts[i]]
		ctx.results[i] = ir_analyze_func(inst.node, false)
	}
}

Ir_Pass2_Ctx :: struct {
	fn_nodes: []u32,
}

ir_pass2_worker :: proc(worker_id: int, start: int, end: int, user_data: rawptr) {
	_ = worker_id
	ctx := (^Ir_Pass2_Ctx)(user_data)
	for i in start ..< end {
		_ = ir_analyze_func(ctx.fn_nodes[i], true)
	}
}

ir_analyze :: proc(stmts: []u32) {
	ir_node_range = make([]Int_Range, len(nodes), vmem.arena_allocator(&c_arena))
	ir_func_ret = make(map[u32]Int_Range, 32, vmem.arena_allocator(&c_arena))

	// Collect int-returning direct functions for Pass 1.
	int_insts := make([dynamic]int, 0, 64, context.temp_allocator)
	for inst, ii in ck_insts {
		if !inst.used {
			continue
		}
		fn := inst.node
		if .Generator in nodes[fn].flags {
			continue
		}
		ft := types[nodes[fn].type]
		if types[ft.a].kind != .Int {
			continue
		}
		append(&int_insts, ii)
	}

	// Pass 1 (2 rounds): infer return ranges of direct functions returning int.
	if len(int_insts) < 64 || par_worker_count() <= 1 {
		for _ in 0 ..< 2 {
			for ii in int_insts {
				inst := ck_insts[ii]
				r := ir_analyze_func(inst.node, false)
				if r.has_lo || r.has_hi {
					ir_func_ret[inst.sym] = r
				} else {
					delete_key(&ir_func_ret, inst.sym)
				}
				free_all(context.temp_allocator)
			}
		}
	} else {
		// Round-parallel Pass 1: each round reads frozen `ir_func_ret` and merges deterministically at barrier.
		p1_results := make([]Int_Range, len(int_insts), context.temp_allocator)
		for _ in 0 ..< 3 {
			p1_ctx := Ir_Pass1_Ctx{insts = int_insts[:], results = p1_results}
			par_for(len(int_insts), 64, 16, .Stage, &p1_ctx, ir_pass1_worker)
			par_reset_stage()
			changed := false
			for ii, idx in int_insts {
				inst := ck_insts[ii]
				r := p1_results[idx]
				prev, had := ir_func_ret[inst.sym]
				if r.has_lo || r.has_hi {
					if !had || prev != r {
						ir_func_ret[inst.sym] = r
						changed = true
					}
				} else if had {
					delete_key(&ir_func_ret, inst.sym)
					changed = true
				}
			}
			if !changed {
				break
			}
		}
	}

	// Pass 2: record exact proven ranges for every function, method, and module-level statement.
	// Every live function instance and class method owns a disjoint AST subtree, so `ir_node_range`
	// writes are disjoint and race-free.
	fn_nodes := make([dynamic]u32, 0, len(ck_insts) + len(cmethods), context.temp_allocator)
	seen_fn := make(map[u32]struct{}, len(ck_insts) + len(cmethods), context.temp_allocator)
	dup_nodes := make([dynamic]u32, 0, 4, context.temp_allocator)
	for inst in ck_insts {
		if inst.used {
			if inst.node not_in seen_fn {
				seen_fn[inst.node] = {}
				append(&fn_nodes, inst.node)
			} else {
				append(&dup_nodes, inst.node)
			}
		}
	}
	for ci in classes {
		for m in ci.methods {
			mn := cmethods[m].node
			if mn not_in seen_fn {
				seen_fn[mn] = {}
				append(&fn_nodes, mn)
			} else {
				append(&dup_nodes, mn)
			}
		}
	}
	if progress_mode != .Off && len(fn_nodes) >= 64 {
		progress_stage_update("analyzing int ranges")
	}
	p2_ctx := Ir_Pass2_Ctx{fn_nodes = fn_nodes[:]}
	par_for(len(fn_nodes), 64, 32, .Stage, &p2_ctx, ir_pass2_worker)
	par_reset_stage()
	for fn in dup_nodes {
		_ = ir_analyze_func(fn, true)
	}

	st := IR_State{
		in_func = false,
		record  = true,
		loops   = make([dynamic]IR_Loop_Acc, 0, 4, context.temp_allocator),
	}
	env := ir_env_new(true)
	ir_analyze_block(&st, &env, stmts)
	free_all(context.temp_allocator)
}
