package main

import "core:fmt"

// ===========================================================================================================
// Decorators (F6): the parser turns `@d def f` into plain statements, so that no later stage knows about decorators.
// docs/DESIGN.md "Closures, cells, decorators and descriptors".
//
//   module level, or inside a function
//        @d1
//        @d2(x)
//        def f(...): ...        ==>   __canopy_dcN = d2(x)                    (only for a decorator that is a call: evaluated before the def, top down)
//                                     def __canopy_decoK_f(...): ...
//                                     f = d1(__canopy_dcN(__canopy_decoK_f))
//        `f` is then an ordinary variable holding whatever the decorators returned. A nested def is lifted by closures.odin as usual.
//
//   class body, a method with a receiver (a property, a method with a user decorator)
//        @property
//        def value(self): ...   ==>   def __canopy_decoK_value(self): ...      (stays a method of the class)
//                                     value = property(C.__canopy_decoK_value)     (a class-body assignment: p_class_attrs moves it behind the class
//                                                                                    as `C.value = ...`, a class attribute)
//        A name that the class body has bound before (`value` in `@value.setter`) is read as `C.value` in the decorator expression.
//
//   class body, @staticmethod / @classmethod (the innermost decorator): the function has no receiver of the class's type, so it is a module-level
//        function placed before the class; `m = staticmethod(__canopy_decoK_m)` is the class-body assignment.
//
//   The class becomes a hierarchy class (Node_Flag.Decorated): attributes are looked up at run time, which applies the descriptors
//   (runtime/rt_descr.inc). A class decorator is a compile error: a class is not a value of the program (F10).
//
// The hidden name of the def keeps the name in `deco_base` (and the class in `deco_owner` for a function hoisted out of a class body), so that
// __name__ / __qualname__ and the error messages say `f` / `C.m` as in CPython.
// ===========================================================================================================

@(thread_local) deco_base:      map[u32]string // hidden def name -> the name in the source
@(thread_local) deco_owner:     map[u32]string // hidden def name of a function hoisted out of a class body -> the class name
@(thread_local) deco_counter:   int
@(thread_local) p_class_decorated: bool // the class body being parsed had a decorated member

// The name of a function as __qualname__ shows it: `f`, or `C.m` for a method (`cls` is the class when the function is a method of it).
display_qual :: proc(id: u32, cls: string) -> string {
	id := id
	for orig, mangled := ld_display_names[id]; mangled; orig, mangled = ld_display_names[id] {
		id = orig
	}
	if base, hidden := deco_base[id]; hidden {
		owner := deco_owner[id]
		if owner == "" {
			owner = cls
		}
		if owner != "" {
			return fmt.aprintf("%s.%s", owner, base)
		}
		return base
	}
	if cls != "" {
		return fmt.aprintf("%s.%s", cls, intern_get(id))
	}
	return intern_get(id)
}

// The name of a function in the source: the hidden name of a decorated def reads as the original.
display_name :: proc(id: u32) -> string {
	id := id
	for orig, mangled := ld_display_names[id]; mangled; orig, mangled = ld_display_names[id] {
		id = orig
	}
	if base, hidden := deco_base[id]; hidden {
		return base
	}
	return intern_get(id)
}

p_deco_is_name :: proc(e: u32, text: string) -> bool {
	return nodes[e].kind == .Name && intern_get(nodes[e].a) == text
}

// Names bound by the statements of the class body parsed so far: the defs (hidden or not) and the class-body assignments.
p_deco_bound :: proc(body: []u32, name: u32) -> bool {
	for s in body {
		sn := nodes[s]
		if sn.kind == .Func_Def && sn.a == name {
			return true
		}
		if sn.kind == .Assign && nodes[sn.a].kind == .Name && nodes[sn.a].a == name {
			return true
		}
	}
	return false
}

// The decorator expression as the code behind the class sees it: a name that the class body bound before is read from the class (`C.value`).
p_deco_expr :: proc(e: u32, body: []u32, cls: u32) -> u32 {
	nd := nodes[e]
	#partial switch nd.kind {
	case .Name:
		if p_deco_bound(body, nd.a) {
			return node_add(Node{kind = .Attribute, pos = nd.pos, a = p_mk(.Name, nd.pos, cls), b = nd.a})
		}
	case .Attribute:
		nodes[e].a = p_deco_expr(nd.a, body, cls)
	case .Call:
		nodes[e].a = p_deco_expr(nd.a, body, cls)
		args := list_get(nd.b)
		for arg, i in args {
			r := p_deco_expr(arg, body, cls)
			list_get(nd.b)[i] = r
		}
	}
	return e
}

// `@d ... def f` and `@d ... class C` (the current token is the `@`).
p_parse_decorated :: proc(out: ^[dynamic]u32) {
	start := p_pos()
	decs := make([dynamic]u32, 0, 4, context.temp_allocator)
	for p_is_op("@") {
		p_advance()
		append(&decs, p_parse_expr())
		if p_kind() != .Newline {
			p_unexpected()
		}
		p_advance()
	}
	if p_kind() == .Name && p_cur_kw() == .Class {
		p_parse_class(out, decs[:])
		return
	}
	if p_kind() == .Name && p_cur_kw() == .Async && p_tok_kind(p_tok + 1) == .Name && p_tok_text(p_tok + 1) == "def" {
		p_advance()
		p_async_def = true
	}
	if p_kind() != .Name || p_cur_kw() != .Def {
		p_fail(p_pos(), "expected a function definition after a decorator")
	}
	in_body := p_in_class && !p_in_func && p_depth == 1
	def := p_parse_def()
	name := nodes[def].a
	text := intern_get(name)
	hidden := intern(fmt.tprintf("__canopy_deco%d_%s", deco_counter, text))
	deco_counter += 1
	if deco_base == nil {
		deco_base = make(map[u32]string)
		deco_owner = make(map[u32]string)
	}
	deco_base[hidden] = text
	nodes[def].a = hidden
	last := decs[len(decs) - 1]
	if in_body {
		cls := p_cur_class
		p_class_decorated = true
		value: u32
		if p_deco_is_name(last, "staticmethod") || p_deco_is_name(last, "classmethod") {
			deco_owner[hidden] = intern_get(cls)
			append(&p_hoisted, def)
			value = p_mk(.Name, start, hidden)
		} else {
			append(out, def)
			value = node_add(Node{kind = .Attribute, pos = start, a = p_mk(.Name, start, cls), b = hidden})
		}
		for i := len(decs) - 1; i >= 0; i -= 1 {
			value = p_mk(.Call, start, p_deco_expr(decs[i], out[:], cls), list_add([]u32{value}))
		}
		append(out, node_add(Node{kind = .Assign, pos = start, a = p_mk(.Name, start, name), b = value}))
		return
	}
	// a decorator that is a call (a decorator factory) runs before the def, top down; a name or an attribute is read at the end
	for &d in decs {
		if nodes[d].kind == .Call {
			temp := intern(fmt.tprintf("__canopy_dc%d", deco_counter))
			deco_counter += 1
			append(out, node_add(Node{kind = .Assign, pos = start, a = p_mk(.Name, start, temp), b = d}))
			d = p_mk(.Name, start, temp)
		}
	}
	p_emit_def(out, def)
	// Attach PEP 649 __annotate__(format) to decorated functions that carry annotations (e.g. functools.singledispatch.register).
	ann_pairs := make([dynamic]u32, 0, 8, context.temp_allocator)
	dparams := list_get(nodes[def].b)
	for k := 0; k + 2 < len(dparams); k += 3 {
		ann, _ := param_split(dparams[k + 1])
		if ann != 0 {
			aval: u32
			if p_future_annotations {
				if txt, ok := p_ann_text[ann]; ok {
					aval = node_add(Node{kind = .Str_Lit, pos = nodes[ann].pos, a = txt})
				}
			}
			if aval == 0 {
				aval = ck_copy_node(ann)
			}
			append(&ann_pairs, node_add(Node{kind = .Str_Lit, pos = nodes[ann].pos, a = dparams[k]}), aval)
		}
	}
	if ret_ann := nodes[def].d; ret_ann != 0 {
		rval: u32
		if p_future_annotations {
			if txt, ok := p_ann_text[ret_ann]; ok {
				rval = node_add(Node{kind = .Str_Lit, pos = nodes[ret_ann].pos, a = txt})
			}
		}
		if rval == 0 {
			rval = ck_copy_node(ret_ann)
		}
		append(&ann_pairs, node_add(Node{kind = .Str_Lit, pos = nodes[ret_ann].pos, a = intern("return")}), rval)
	}
	if len(ann_pairs) > 0 {
		ann_name := intern(fmt.tprintf("__canopy_ann%d", deco_counter))
		deco_counter += 1
		ann_dict := p_mk(.Dict_Display, start, list_add(ann_pairs[:]))
		ann_body := list_add([]u32{p_mk(.Return, start, ann_dict)})
		ann_params := list_add([]u32{intern("__canopy_fmt"), 0, 0})
		ann_fn := node_add(Node{kind = .Func_Def, pos = start, a = ann_name, b = ann_params, c = ann_body})
		p_emit_def(out, ann_fn)
		ann_attr := node_add(Node{kind = .Attribute, pos = start, a = p_mk(.Name, start, hidden), b = intern("__annotate__")})
		append(out, node_add(Node{kind = .Assign, pos = start, a = ann_attr, b = p_mk(.Name, start, ann_name)}))
	}
	value := p_mk(.Name, start, hidden)
	for i := len(decs) - 1; i >= 0; i -= 1 {
		value = p_mk(.Call, start, decs[i], list_add([]u32{value}))
	}
	append(out, node_add(Node{kind = .Assign, pos = start, a = p_mk(.Name, start, name), b = value}))
}
