package main

import "core:fmt"
import "core:strconv"
import "core:strings"

// ===========================================================================================================
// Generator functions (F9). See docs/DESIGN.md "Generators".
//
// A def flagged Node_Flag.Generator compiles to two C functions and a frame:
//   struct gf_<f> { rt_gen g; <every parameter and local of the def>; <iterators the body keeps>; }   the heap frame
//   static int gf_<f>_resume(rt_gen *g_, int mode, rt_val sent, rt_val *out)                          the body
//   rt_val py_<f>(<params>)                                                                            the factory: builds the frame, returns the generator
// The names `py_x` of the locals are macros for `(fr->py_x)` while the body is written, so the ordinary emitter code works on the frame
// unchanged. A yield stores the value in *out and the resume point in g.pc, pops the `try` frames the function has pushed, and returns 1;
// the body starts with `switch (fr->g.pc)` that jumps to the label `gl<k>` after that yield. A yield inside a `try` is re-entered through
// the `try` statement: the label `gtr<id>` in front of it runs rt_try_push and setjmp again, and the dispatch `if (rs) switch (pc) ...`
// at the top of its body goes on to the next level (placeholders `/*GENLABEL id*/`, `/*GENDISPATCH id*/`, `/*GENSWITCH*/`, replaced
// when the whole body is known). A `for` loop of a generator keeps its iterator and its cursor in the frame (emg_loop_open), so the body
// can be entered in the middle. A yield is only emitted as the whole value of a statement, or the right side of an assignment: what the
// statement computed before the yield is not kept across it.
// ===========================================================================================================

Em_Gen :: struct {
	active: bool,
	frame_temps: bool, // every temporary is a frame field (the def holds a parenthesised yield, see gen_nested)
	async_gen: bool, // the def is an async generator: a yield hands rt_agen_wrap(v) to the driver
	fields: [dynamic]string, // extra frame fields: iterators and cursors, as C declarations
	yields: [dynamic][dynamic][2]int, // for each yield point (pc - 1): the regions around it, outermost first, as (kind, id): kind 0 try body or finally region (id of the try), 1 except clause body (label id), 2 finally body (id of the try)
	saves: map[string]string, // per handler "h<label>" / finally body "f<id>": the statements that keep its C locals in frame fields at a yield
	restores: map[string]string, // and the statements that read them back at the resume label
}

@(thread_local) em_gen: Em_Gen

// The names (interned) of the generator defs that hold a parenthesised yield (set by the parser; a def is keyed by its name because the
// checker copies a def per argument type, so node ids differ; a same-named def only costs frame temporaries). Their temporaries live in the
// frame: the C locals of the resume function do not survive a yield, and the operands computed before the yield are used after it.
@(thread_local) gen_nested: map[u32]bool

emg_field :: proc(ctype: string) -> string {
	name := fmt.aprintf("gx%d", len(em_gen.fields))
	append(&em_gen.fields, fmt.aprintf("%s %s;", ctype, name))
	return fmt.aprintf("fr->%s", name)
}

// A new yield point at a statement inside the regions of em_ctx; its number is the value of g.pc after it.
emg_point :: proc(pos: u32) -> int {
	chain := make([dynamic][2]int)
	for c in em_ctx {
		#partial switch c.kind {
		case .Try_Body, .Fin:
			append(&chain, [2]int{0, c.id})
		case .Handler:
			append(&chain, [2]int{1, c.lab})
		case .Fin_Body:
			append(&chain, [2]int{2, c.id})
		}
	}
	append(&em_gen.yields, chain)
	return len(em_gen.yields)
}

// The generator leaves the function: the `try` frames it pushed are popped, innermost first (the dispatch pushes them again).
emg_pops :: proc() {
	for k := len(em_ctx) - 1; k >= 0; k -= 1 {
		c := em_ctx[k]
		#partial switch c.kind {
		case .Try_Body:
			em_ln(fmt.tprintf("rt_try_pop(&t%d);", c.id))
		case .Fin:
			em_ln(fmt.tprintf("rt_try_pop(&f%d);", c.id))
		case .Handler:
			// the exception being handled and the handled exception the clause will restore live in C locals: keep them in the frame
			key := fmt.aprintf("h%d", c.lab)
			if key not_in em_gen.saves {
				a := emg_field("rt_val")
				b := emg_field("rt_val")
				em_gen.saves[key] = fmt.aprintf("%s = ex%d; %s = t%d.handled;", a, c.id, b, c.id)
				em_gen.restores[key] = fmt.aprintf("ex%d = %s; t%d.handled = %s;", c.id, a, c.id, b)
			}
			em_ln(em_gen.saves[key])
		case .Fin_Body:
			key := fmt.aprintf("f%d", c.id)
			if key not_in em_gen.saves {
				s := emg_field("int")
				e := emg_field("rt_val")
				h := emg_field("rt_val")
				r := emg_field("rt_val")
				em_gen.saves[key] = fmt.aprintf("%s = fs%d; %s = fe%d; %s = fh%d; %s = fr%d;", s, c.id, e, c.id, h, c.id, r, c.id)
				em_gen.restores[key] = fmt.aprintf("fs%d = %s; fe%d = %s; fh%d = %s; fr%d = %s;", c.id, s, c.id, e, c.id, h, c.id, r)
			}
			em_ln(em_gen.saves[key])
		}
	}
}

// `yield v`: the value of the expression is what send() delivers.
emg_yield :: proc(n: Node) -> string {
	if !em_gen.active {
		em_internal(n.pos, "a yield outside a generator function")
	}
	args := list_get(n.b)
	v := em_lower(args[0])
	val := em_box(v, nodes[args[0]].type)
	k := emg_point(n.pos)
	if em_gen.async_gen {
		em_ln("*out = rt_agen_wrap(", val, ");")
	} else {
		em_ln("*out = ", val, ";")
	}
	emg_pops()
	em_ln(fmt.tprintf("fr->g.pc = %d;", k))
	if em_use_mod_frames {
		em_ln("rt_mod_frame_pop();")
	}
	em_ln("rt_leave();")
	em_ln("return 1;")
	em_ln(fmt.tprintf("gl%d: ;", k))
	em_ln("rs = 0;")
	em_ln("rt_gen_resume_check(mode, sent);")
	return em_temp(TY_VALUE, "sent")
}

// `yield from e`: the delegate lives in the frame; rt_gen_yield_from does one step of the delegation.
emg_yield_from :: proc(n: Node) -> string {
	if !em_gen.active {
		em_internal(n.pos, "a yield from outside a generator function")
	}
	args := list_get(n.b)
	v := em_lower(args[0])
	f := emg_field("rt_iter")
	make_iter := "rt_await_iter" if n.builtin == .Await else "rt_val_iter"
	v_box := em_temp(TY_VALUE, em_box(v, nodes[args[0]].type))
	em_ln(f, " = ", make_iter, "(", v_box, ");")
	em_ln("fr->g.waiting = (", f, ".kind == RT_IT_OBJ && ", f, ".u.o) ? rt_val_obj(", f, ".u.o) : ", v_box, ";")
	k := emg_point(n.pos)
	em_ln("ym = RT_GEN_SEND;")
	em_ln("ys = rt_val_none();")
	em_ln("for (;;) {")
	em_ind += 1
	em_ln("if (!rt_gen_yield_from(&", f, ", ym, ys, &yo)) {")
	em_ind += 1
	em_ln("break;")
	em_ind -= 1
	em_ln("}")
	em_ln("*out = yo;")
	emg_pops()
	em_ln(fmt.tprintf("fr->g.pc = %d;", k))
	if em_use_mod_frames {
		em_ln("rt_mod_frame_pop();")
	}
	em_ln("rt_leave();")
	em_ln("return 1;")
	em_ln(fmt.tprintf("gl%d: ;", k))
	em_ln("rs = 0;")
	em_ln("ym = mode;")
	em_ln("ys = sent;")
	em_ind -= 1
	em_ln("}")
	em_ln("fr->g.waiting = rt_val_none();")
	return em_temp(TY_VALUE, "yo")
}

// `return v` of a generator outside a `try`: the value goes to StopIteration.value.
emg_return :: proc(n: Node) {
	val := "rt_val_none()"
	if n.a != 0 {
		v := em_lower(n.a)
		val = em_coerce(v, nodes[n.a].type, TY_VALUE, n.pos)
	}
	em_ln("*out = ", val, ";")
	if em_use_mod_frames {
		em_ln("rt_mod_frame_pop();")
	}
	em_ln("rt_leave();")
	em_ln("return 0;")
}

// The head of a `for` loop in a generator: the iterator and the current item are frame fields, so the body can be entered from the dispatch.
emg_loop_open :: proc(it: u32) -> Em_Loop {
	n := nodes[it]
	src: string
	if (n.kind == .Call && n.builtin == .Range) || emi_is_iter(it) {
		src = emi_source(it)
	} else {
		v := em_lower(it)
		src = em_temp_c("rt_iter", fmt.tprintf("rt_val_iter(%s)", em_box(v, n.type)))
	}
	iter := emg_field("rt_iter")
	cur := emg_field("rt_val")
	em_ln(iter, " = ", src, ";")
	em_ln("while (rt_iter_next(&", iter, ", &", cur, ")) {")
	em_ind += 1
	return Em_Loop{cur, TY_VALUE}
}

// The text of the placeholders once every yield point is known.
emg_finish :: proc(body: string) -> string {
	used := make(map[[2]int]bool, 8, context.temp_allocator)
	for chain in em_gen.yields {
		for key in chain {
			used[key] = true
		}
	}
	target :: proc(chain: [dynamic][2]int, level: int, k: int) -> string {
		if level < len(chain) {
			key := chain[level]
			switch key[0] {
			case 1:
				return fmt.tprintf("gh%d", key[1])
			case 2:
				return fmt.tprintf("gfb%d", key[1])
			}
			return fmt.tprintf("gtr%d", key[1])
		}
		return fmt.tprintf("gl%d", k)
	}
	// the `case` list that continues the dispatch inside the region `key`
	cases :: proc(key: [2]int) -> string {
		list := make([dynamic]string, context.temp_allocator)
		for chain, i in em_gen.yields {
			for ck, level in chain {
				if ck == key {
					append(&list, fmt.tprintf("case %d: goto %s;", i + 1, target(chain, level + 1, i + 1)))
				}
			}
		}
		return strings.join(list[:], " ", context.temp_allocator)
	}
	sb: strings.Builder
	strings.builder_init(&sb, context.temp_allocator)
	lines := strings.split(body, "\n", context.temp_allocator)
	for line, li in lines {
		t := strings.trim_space(line)
		indent := line[:len(line) - len(strings.trim_left_space(line))]
		if t == "/*GENSWITCH*/" {
			strings.write_string(&sb, fmt.tprintf("%sswitch (fr->g.pc) {{\n%scase 0: break;\n", indent, indent))
			for chain, i in em_gen.yields {
				strings.write_string(&sb, fmt.tprintf("%scase %d: goto %s;\n", indent, i + 1, target(chain, 0, i + 1)))
			}
			strings.write_string(&sb, fmt.tprintf("%sdefault: break;\n%s}}\n", indent, indent))
		} else if strings.has_prefix(t, "/*GENDISPATCH ") {
			id, _ := strconv.parse_int(t[len("/*GENDISPATCH "):len(t) - 2])
			cs := cases({0, id})
			if cs != "" {
				strings.write_string(&sb, fmt.tprintf("%sif (rs) {{ switch (fr->g.pc) {{ %s default: break; }} }}\n", indent, cs))
			}
		} else if strings.has_prefix(t, "/*GENHLABEL ") {
			lab, _ := strconv.parse_int(t[len("/*GENHLABEL "):len(t) - 2])
			if used[{1, lab}] {
				strings.write_string(&sb, fmt.tprintf("%sif (rs) {{ gh%d: ; %s switch (fr->g.pc) {{ %s default: break; }} }}\n", indent, lab, em_gen.restores[fmt.tprintf("h%d", lab)], cases({1, lab})))
			}
		} else if strings.has_prefix(t, "/*GENFLABEL ") {
			id, _ := strconv.parse_int(t[len("/*GENFLABEL "):len(t) - 2])
			if used[{2, id}] {
				strings.write_string(&sb, fmt.tprintf("%sif (rs) {{ gfb%d: ; %s switch (fr->g.pc) {{ %s default: break; }} }}\n", indent, id, em_gen.restores[fmt.tprintf("f%d", id)], cases({2, id})))
			}
		} else if strings.has_prefix(t, "/*GENLABEL ") {
			id, _ := strconv.parse_int(t[len("/*GENLABEL "):len(t) - 2])
			if used[{0, id}] {
				strings.write_string(&sb, fmt.tprintf("%sgtr%d: ;\n", indent, id))
			}
		} else {
			strings.write_string(&sb, line)
			if li + 1 < len(lines) {
				strings.write_byte(&sb, '\n')
			}
		}
	}
	return strings.to_string(sb)
}

emg_function :: proc(fn: u32, cname: string) {
	n := nodes[fn]
	ft := types[n.type]
	fname := cname if cname != "" else fmt.tprintf("py_%s", intern_get(n.a))
	sname := fmt.tprintf("gf_%s", fname)
	Var :: struct {
		decl:  string,
		name:  string,
		zero:  string,
		ctype: string,
		param: bool,
	}
	vars := make([dynamic]Var, context.temp_allocator)
	params := list_get(n.b)
	ptypes := list_get(ft.b)
	declared := make([dynamic]u32, context.temp_allocator)
	for k in 0 ..< len(params) / 3 {
		append(&declared, params[3 * k])
		name := fmt.tprintf("py_%s", intern_get(params[3 * k]))
		append(&vars, Var{em_cdecl(em_c_type(ptypes[k]), name), name, "", "", true})
		psym := params[3 * k + 2]
		if psym != 0 && symbols[psym].needs_set_flag {
			append(&vars, Var{fmt.tprintf("rt_bool %s", em_flag_name(psym)), em_flag_name(psym), "true", "rt_bool", false})
		}
	}
	if locals, ok := em_func_locals[fn]; ok {
		for lid in locals {
			lsym := symbols[lid]
			seen := false
			for id in declared {
				if id == lsym.name {
					seen = true
				}
			}
			if seen {
				continue
			}
			append(&declared, lsym.name)
			name := fmt.tprintf("py_%s", intern_get(lsym.name))
			append(&vars, Var{em_cdecl(em_c_type(lsym.type), name), name, em_zero(lsym.type), em_c_type(lsym.type), false})
			if lsym.needs_set_flag {
				flag := em_flag_name(lid)
				append(&vars, Var{fmt.tprintf("rt_bool %s", flag), flag, "false", "rt_bool", false})
			}
		}
	}

	em_tmp = 0
	em_ret = TY_VALUE
	em_cur_func = fn
	em_vol_temps = em_has_try(n.c)
	em_gen = Em_Gen{active = true}
	em_gen.frame_temps = gen_nested[n.a] || .Gen_Nested in n.flags
	em_gen.async_gen = .Async_Gen in n.flags
	mark := len(em_out.buf)
	em_ind = 1
	em_ln("/*GENSWITCH*/")
	em_block(n.c)
	em_ln("*out = rt_val_none();")
	if em_use_mod_frames {
		em_ln("rt_mod_frame_pop();")
	}
	em_ln("rt_leave();")
	em_ln("return 0;")
	em_vol_temps = false
	body := strings.clone(string(em_out.buf[mark:]), context.temp_allocator)
	resize(&em_out.buf, mark)
	em_gen.active = false
	em_cur_func = 0
	body = emg_finish(body)

	em_ind = 0
	em_ln("struct ", sname, " {")
	em_ln("    rt_gen g;")
	for v in vars {
		em_ln("    ", v.decl, ";")
	}
	for f in em_gen.fields {
		em_ln("    ", f)
	}
	em_ln("};")
	for v in vars {
		em_ln("#define ", v.name, " (fr->", v.name, ")")
	}
	em_ln("static int ", sname, "_resume(rt_gen *g_, int mode, rt_val sent, rt_val *out) {")
	em_ln("    struct ", sname, " *fr = (struct ", sname, " *)g_;")
	em_ln("    volatile int rs = (fr->g.pc != 0);")
	em_ln("    int ym = 0;")
	em_ln("    rt_val ys = rt_val_none();")
	em_ln("    rt_val yo = rt_val_none();")
	em_ln("    (void)fr; (void)rs; (void)ym; (void)ys; (void)yo; (void)mode; (void)sent; (void)out;")
	em_ln("    rt_enter();")
	if em_use_mod_frames {
		em_ln("    rt_mod_frame_push(", emf_c_lit(em_func_mod_name(fn)), ");")
	}
	strings.write_string(&em_out, body)
	em_ln("}")
	for v in vars {
		em_ln("#undef ", v.name)
	}
	em_ln()

	em_ln(em_signature(fn, cname), " {")
	cls := "&rt_gen_class"
	if .Async_Gen in n.flags {
		cls = "&rt_agen_class"
	} else if .Coroutine in n.flags {
		cls = "&rt_coro_class"
	}
	gname := demangle_text(intern_get(n.a))
	if strings.has_prefix(gname, "__genexpr_") || strings.contains(gname, "__genexpr_") {
		gname = "<genexpr>"
	}
	em_ln("    struct ", sname, " *fr = (struct ", sname, " *)rt_obj_new(", cls, ", sizeof *fr);")
	em_ln("    rt_gen_init(&fr->g, ", sname, "_resume, ", emf_c_lit(gname), ");")
	for v in vars {
		if v.param {
			em_ln("    fr->", v.name, " = ", v.name, ";")
		} else if strings.has_prefix(v.zero, "{") {
			em_ln("    fr->", v.name, " = (", v.ctype, ")", v.zero, ";")
		} else {
			em_ln("    fr->", v.name, " = ", v.zero, ";")
		}
	}
	em_ln("    return rt_val_obj(&fr->g.base);")
	em_ln("}")
	em_ln()
	em_gen = Em_Gen{}
}
