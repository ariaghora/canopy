package main

import "core:fmt"
import "core:strings"

// ===========================================================================================================
// Classes created at run time (F10, scope items 3 to 6).
//
// A class statement that is not a plain module-level class of the static kind (docs/DESIGN.md, "Class core") is a run-time class: a class in a
// function, in a block, inside another class, a class with a keyword (`metaclass=`), a decorated class, and a class whose base is not a class
// of the static kind. The parser rewrites it into what CPython does:
//
//     class K(B, metaclass=M, x=1):                 def __canopy_cbodyN_K():                     (the class body, as a function)
//         v = 1                                         __canopy_cbN_v = 1
//         def f(self): ...                ==>           def f(self): ...    (bound to __canopy_cbN_f)
//                                                       return {"v": __canopy_cbN_v, "f": __canopy_cbN_f}
//                                                   K = M("K", (B,), __canopy_cbodyN_K(), x=1)      (type(...) without metaclass=)
//
// The names the body binds are renamed to hidden locals of the body function (rtc_rename): a method or a lambda of the body that reads the same
// name finds the enclosing function or the module, as in CPython (a class body is not an enclosing scope). A zero-argument `super()` of a method reads
// the hidden variable __canopy_clsN_K, which holds the class (CPython's __class__ cell); it is only made when the body uses super().
// The run time makes the class object: runtime/rt_cls.inc.
// ===========================================================================================================

@(thread_local) p_rt_cls:         u32 // the hidden variable of the run-time class whose body is being parsed (0 outside such a body)
@(thread_local) p_rt_depth:       int // p_depth of the statements of that body
@(thread_local) p_rtc_counter:    int
@(thread_local) p_static_classes: map[u32]bool // module-level classes of the static kind
@(thread_local) rtc_targets:      map[u32]bool // the names that a run-time class statement binds
@(thread_local) cb_body_names:    map[u32]bool // hidden body functions: the qualified name of a def in one reads `K.f`, not `K.<locals>.f`

@(thread_local) rn_prefix: string // the prefix of the hidden locals of the body being renamed
@(thread_local) rn_bound:  [dynamic]u32 // the names the body has bound so far, in the order of their first binding
@(thread_local) rn_keys:   [dynamic]u32 // the names of the class namespace (rn_bound without the names the body deleted)
@(thread_local) rn_uncond: [dynamic]u32 // the names unconditionally bound at top-level of the body and not deleted
@(thread_local) rn_ns_var: u32 // the parameter name `__canopy_nsN` holding the prepared namespace mapping
@(thread_local) rn_anns:   [dynamic][2]u32 // (name, annotation_expr) pairs from top-level Ann_Assign in a runtime class body

@(thread_local) rn_skip: map[u32]bool // the names the body declares `global` or `nonlocal`: they stay what they are, the body function declares them too

rn_hidden :: proc(name: u32) -> bool {
	return strings.has_prefix(intern_get(name), "__canopy_")
}

rn_mangle :: proc(name: u32) -> u32 {
	return intern(strings.concatenate({rn_prefix, intern_get(name)}, context.temp_allocator))
}

rn_ns_sub :: proc(pos: u32, name: u32) -> Node {
	return Node{kind = .Subscript, pos = pos, a = p_mk(.Name, pos, rn_ns_var), b = rtc_str(pos, intern_get(name))}
}

rn_ns_sub_node :: proc(pos: u32, name: u32) -> u32 {
	return node_add(rn_ns_sub(pos, name))
}

rn_record_bind :: proc(name: u32, top: bool) {
	if rn_hidden(name) || rn_skip[name] {
		return
	}
	if !cb_is_bound(rn_bound[:], name) {
		append(&rn_bound, name)
		append(&rn_keys, name)
	} else if !cb_is_bound(rn_keys[:], name) {
		append(&rn_keys, name)
	}
	if top && !cb_is_bound(rn_uncond[:], name) {
		append(&rn_uncond, name)
	}
}

rn_remove_uncond :: proc(name: u32) {
	for k in 0 ..< len(rn_uncond) {
		if rn_uncond[k] == name {
			ordered_remove(&rn_uncond, k)
			break
		}
	}
}

// A read of a name that the body bound before runs in the class namespace; any other name reads the enclosing scope.
rn_expr :: proc(e: u32) {
	if e == 0 {
		return
	}
	nd := nodes[e]
	#partial switch nd.kind {
	case .Name:
		if !rn_hidden(nd.a) && !rn_skip[nd.a] && cb_is_bound(rn_uncond[:], nd.a) {
			nodes[e] = rn_ns_sub(nd.pos, nd.a)
		}
	case .Unary, .Attribute, .Starred:
		rn_expr(nd.a)
	case .Binary, .Bool_Op, .Subscript:
		rn_expr(nd.a)
		rn_expr(nd.b)
	case .Compare:
		rn_expr(nd.a)
		words := list_get(nd.b)
		for i := 1; i < len(words); i += 2 {
			rn_expr(words[i])
		}
	case .If_Exp, .Slice:
		rn_expr(nd.a)
		rn_expr(nd.b)
		rn_expr(nd.c)
	case .Call:
		rn_expr(nd.a)
		for arg in list_get(nd.b) {
			rn_expr(arg)
		}
		kws := list_get(nd.c)
		for i := 1; i < len(kws); i += 2 {
			rn_expr(kws[i])
		}
	case .List_Display, .Tuple_Display, .Set_Display, .Dict_Display:
		for item in list_get(nd.a) {
			rn_expr(item)
		}
	case .List_Comp, .Gen_Exp:
		clauses := list_get(nd.b)
		if len(clauses) > 0 {
			rn_expr(nodes[clauses[0]].b) // only the first iterable runs in the class namespace
		}
	case .Lambda:
		params := list_get(nd.a)
		for k := 0; k + 2 < len(params); k += 3 {
			_, dflt := param_split(params[k + 1])
			rn_expr(dflt)
		}
	case .Walrus:
		rn_expr(nd.b) // `(name := value)` in a class body binds `name` in the class namespace, after the value has run
		orig := nodes[nd.a].a
		if !rn_hidden(orig) && !rn_skip[orig] {
			rn_record_bind(orig, false)
			nodes[e] = Node{
				kind = .Call,
				pos  = nd.pos,
				a    = p_mk(.Name, nd.pos, intern("__canopy_ns_set")),
				b    = list_add([]u32{p_mk(.Name, nd.pos, rn_ns_var), rtc_str(nd.pos, intern_get(orig)), nd.b}),
			}
		}
	}
}

rn_target :: proc(t: u32, top: bool) {
	nd := nodes[t]
	#partial switch nd.kind {
	case .Name:
		if !rn_hidden(nd.a) && !rn_skip[nd.a] {
			rn_record_bind(nd.a, top)
			nodes[t] = rn_ns_sub(nd.pos, nd.a)
		}
	case .Tuple_Display, .List_Display:
		for e in list_get(nd.a) {
			rn_target(e, top)
		}
	case .Starred:
		rn_target(nd.a, top)
	case:
		rn_expr(t) // an attribute or an item of something: its parts are reads
	}
}

rn_rewrite_block :: proc(ref: u32, prefix_stmt: u32 = 0) -> u32 {
	if ref == 0 && prefix_stmt == 0 {
		return 0
	}
	out := make([dynamic]u32, 0, len(list_get(ref)) + 2, context.temp_allocator)
	if prefix_stmt != 0 {
		append(&out, prefix_stmt)
	}
	for s in list_get(ref) {
		rn_stmt(s, false, &out)
	}
	return list_add(out[:]) if len(out) > 0 else 0
}

rn_rewrite_branch :: proc(ref: u32) -> u32 {
	if ref == 0 {
		return 0
	}
	out := make([dynamic]u32, 0, len(list_get(ref)) + 2, context.temp_allocator)
	for s in list_get(ref) {
		rn_stmt(s, false, &out, true)
	}
	return list_add(out[:]) if len(out) > 0 else 0
}

rn_stmt :: proc(s: u32, top: bool, out: ^[dynamic]u32, track_uncond := false) {
	uncond := top || track_uncond
	nd := nodes[s]
	#partial switch nd.kind {
	case .Break, .Continue:
		append(out, s)
	case .Pass:
		if nd.a != 0 {
			for name in list_get(nd.b) {
				rn_skip[name] = true
			}
		}
		append(out, s)
	case .Expr_Stmt:
		rn_expr(nd.a)
		append(out, s)
	case .Assign:
		rn_expr(nd.b)
		rn_target(nd.a, uncond)
		for t in list_get(nd.c) {
			rn_target(t, uncond)
		}
		append(out, s)
	case .Ann_Assign:
		if top && nodes[nd.a].kind == .Name && !rn_hidden(nodes[nd.a].a) && !rn_skip[nodes[nd.a].a] {
			ann_name := nodes[nd.a].a
			ann_val := nd.b
			if p_future_annotations && nd.d != 0 {
				ann_val = node_add(Node{kind = .Str_Lit, pos = nodes[nd.b].pos, a = nd.d})
			} else {
				rn_expr(nd.b)
			}
			append(&rn_anns, [2]u32{ann_name, ann_val})
			if nd.c != 0 {
				rn_expr(nd.c)
				rn_target(nd.a, top)
				nodes[s] = Node{kind = .Assign, pos = nd.pos, a = nd.a, b = nd.c}
				append(out, s)
			}
			return
		}
		if nd.c != 0 {
			rn_expr(nd.c)
			if nodes[nd.a].kind == .Name && !rn_hidden(nodes[nd.a].a) && !rn_skip[nodes[nd.a].a] {
				rn_target(nd.a, uncond)
				nodes[s] = Node{kind = .Assign, pos = nd.pos, a = nd.a, b = nd.c}
			} else {
				rn_expr(nd.a)
			}
		}
		append(out, s)
	case .Aug_Assign:
		rn_expr(nd.b)
		if nodes[nd.a].kind == .Name {
			name := nodes[nd.a].a
			if !rn_hidden(name) && !rn_skip[name] {
				if cb_is_bound(rn_uncond[:], name) {
					nodes[nd.a] = rn_ns_sub(nodes[nd.a].pos, name)
				} else {
					lhs_read := p_mk(.Name, nodes[nd.a].pos, name)
					bin := node_add(Node{kind = .Binary, pos = nd.pos, a = lhs_read, b = nd.b, op = nd.op})
					rn_record_bind(name, uncond)
					nodes[s] = Node{kind = .Assign, pos = nd.pos, a = rn_ns_sub_node(nodes[nd.a].pos, name), b = bin}
				}
			}
		} else {
			rn_expr(nd.a)
		}
		append(out, s)
	case .If:
		rn_expr(nd.a)
		if uncond {
			before := make([dynamic]u32, len(rn_uncond), len(rn_uncond), context.temp_allocator)
			copy(before[:], rn_uncond[:])
			nodes[s].b = rn_rewrite_branch(nd.b)
			then_u := make([dynamic]u32, len(rn_uncond), len(rn_uncond), context.temp_allocator)
			copy(then_u[:], rn_uncond[:])
			clear(&rn_uncond)
			append(&rn_uncond, ..before[:])
			if nd.c != 0 {
				nodes[s].c = rn_rewrite_branch(nd.c)
				else_u := make([dynamic]u32, len(rn_uncond), len(rn_uncond), context.temp_allocator)
				copy(else_u[:], rn_uncond[:])
				clear(&rn_uncond)
				for nm in then_u {
					if cb_is_bound(else_u[:], nm) {
						append(&rn_uncond, nm)
					}
				}
			} else {
				clear(&rn_uncond)
				for nm in before {
					if cb_is_bound(then_u[:], nm) {
						append(&rn_uncond, nm)
					}
				}
			}
		} else {
			nodes[s].b = rn_rewrite_block(nd.b)
			nodes[s].c = rn_rewrite_block(nd.c)
		}
		append(out, s)
	case .While:
		rn_expr(nd.a)
		nodes[s].b = rn_rewrite_block(nd.b)
		append(out, s)
	case .For:
		rn_expr(nd.b)
		prefix_stmt: u32
		if nodes[nd.a].kind == .Name && !rn_hidden(nodes[nd.a].a) && !rn_skip[nodes[nd.a].a] {
			orig := nodes[nd.a].a
			mangled := rn_mangle(orig)
			nodes[nd.a].a = mangled
			rn_record_bind(orig, false)
			prefix_stmt = node_add(Node{kind = .Assign, pos = nd.pos, a = rn_ns_sub_node(nd.pos, orig), b = p_mk(.Name, nd.pos, mangled)})
		} else {
			rn_target(nd.a, false)
		}
		nodes[s].c = rn_rewrite_block(nd.c, prefix_stmt)
		append(out, s)
	case .Assert, .Raise:
		rn_expr(nd.a)
		rn_expr(nd.b)
		append(out, s)
	case .Del:
		for t in list_get(nd.a) {
			if nodes[t].kind != .Name || rn_hidden(nodes[t].a) || rn_skip[nodes[t].a] {
				rn_expr(t)
				continue
			}
			name := nodes[t].a
			nodes[t] = rn_ns_sub(nodes[t].pos, name)
			rn_remove_uncond(name)
			if top {
				for k in 0 ..< len(rn_keys) {
					if rn_keys[k] == name {
						ordered_remove(&rn_keys, k)
						break
					}
				}
			}
		}
		append(out, s)
	case .Try:
		nodes[s].a = rn_rewrite_block(nd.a)
		for h in list_get(nd.b) {
			rn_expr(nodes[h].a)
			h_prefix: u32
			if nodes[h].b != 0 && !rn_hidden(nodes[h].b) && !rn_skip[nodes[h].b] {
				orig := nodes[h].b
				mangled := rn_mangle(orig)
				nodes[h].b = mangled
				rn_record_bind(orig, false)
				h_prefix = node_add(Node{kind = .Assign, pos = nodes[h].pos, a = rn_ns_sub_node(nodes[h].pos, orig), b = p_mk(.Name, nodes[h].pos, mangled)})
			}
			nodes[h].c = rn_rewrite_block(nodes[h].c, h_prefix)
		}
		nodes[s].c = rn_rewrite_block(nd.c)
		nodes[s].d = rn_rewrite_block(nd.d)
		append(out, s)
	case .Func_Def:
		params := list_get(nd.b)
		for k := 0; k + 2 < len(params); k += 3 {
			_, dflt := param_split(params[k + 1])
			rn_expr(dflt)
		}
		old := nd.a
		if !rn_hidden(old) && !rn_skip[old] {
			new_name := rn_mangle(old)
			if deco_base == nil {
				deco_base = make(map[u32]string)
				deco_owner = make(map[u32]string)
			}
			deco_base[new_name] = intern_get(old)
			nodes[s].a = new_name
			rn_record_bind(old, uncond)
			append(out, s)
			append(out, node_add(Node{kind = .Assign, pos = nd.pos, a = rn_ns_sub_node(nd.pos, old), b = p_mk(.Name, nd.pos, new_name)}))
		} else {
			append(out, s)
		}
	case .Import:
		words := list_get(nd.a)
		extra := make([dynamic]u32, 0, len(words) / 2, context.temp_allocator)
		for i := 0; i + 1 < len(words); i += 2 {
			mod_id := words[i]
			alias_id := words[i + 1]
			mod_text := intern_get(mod_id)
			dot := strings.index_byte(mod_text, '.')
			orig: u32
			local_name: u32
			if mod_text == "sys" {
				orig = alias_id if alias_id != 0 else mod_id
				words[i + 1] = 0
				local_name = mod_id
			} else if alias_id != 0 {
				orig = alias_id
				if !rn_hidden(orig) && !rn_skip[orig] {
					local_name = rn_mangle(orig)
					words[i + 1] = local_name
				} else {
					local_name = orig
				}
			} else if dot >= 0 {
				orig = intern(mod_text[:dot])
				local_name = orig
			} else {
				orig = mod_id
				if !rn_hidden(orig) && !rn_skip[orig] {
					local_name = rn_mangle(orig)
					words[i + 1] = local_name
				} else {
					local_name = orig
				}
			}
			if !rn_hidden(orig) && !rn_skip[orig] {
				rn_record_bind(orig, uncond)
				append(&extra, node_add(Node{kind = .Assign, pos = nd.pos, a = rn_ns_sub_node(nd.pos, orig), b = p_mk(.Name, nd.pos, local_name)}))
			}
		}
		append(out, s)
		for st in extra {
			append(out, st)
		}
	case .Import_From:
		if nd.d == 1 {
			p_fail(nd.pos, "'from ... import *' in a class body is not supported")
		}
		words := list_get(nd.c)
		extra := make([dynamic]u32, 0, len(words) / 2, context.temp_allocator)
		for i := 0; i + 1 < len(words); i += 2 {
			name_id := words[i]
			alias_id := words[i + 1]
			orig := alias_id if alias_id != 0 else name_id
			if !rn_hidden(orig) && !rn_skip[orig] {
				local_name := rn_mangle(orig)
				words[i + 1] = local_name
				rn_record_bind(orig, uncond)
				append(&extra, node_add(Node{kind = .Assign, pos = nd.pos, a = rn_ns_sub_node(nd.pos, orig), b = p_mk(.Name, nd.pos, local_name)}))
			}
		}
		append(out, s)
		for st in extra {
			append(out, st)
		}
	case:
		p_fail(nd.pos, "this statement in a class body is not supported")
	}
}

// The names a class body may use that only a class created at run time gives their meaning: `__slots__` (the instances refuse other
// attributes), `__init_subclass__` and `__class_getitem__` (implicit classmethods), `__set_name__` (called for the attributes) and the
// metaclass checks of isinstance / issubclass.
rtc_marker_name :: proc(text: string) -> bool {
	return text == "__slots__" || text == "__init_subclass__" || text == "__class_getitem__" || text == "__set_name__" || text == "__instancecheck__" || text == "__subclasscheck__" || text == "__match_args__" || text == "__new__"
}

@(thread_local) p_set_name_seen: int // 0: the tokens were not scanned yet, 1: no `__set_name__` or `__dict__` in the file, 2: the file mentions one

// Does the file mention `__set_name__` or `__dict__`? Then every class of the file is created at run time: the descriptor that has the
// method may be an attribute of any class, and only a run-time class has the live read-only `C.__dict__` of CPython.
p_file_has_set_name :: proc() -> bool {
	if p_set_name_seen == 0 {
		p_set_name_seen = 1
		for i := 0; p_tok_kind(i) != .Endmarker; i += 1 {
			if p_tok_kind(i) == .Name && (p_tok_text(i) == "__set_name__" || p_tok_text(i) == "__dict__" || p_tok_text(i) == "cached_property") {
				p_set_name_seen = 2
				break
			}
		}
	}
	return p_set_name_seen == 2
}

// The statements a class body may hold that only the class made at run time runs: the static class keeps methods and plain assignments.
rtc_body_stmt_keyword :: proc(text: string) -> bool {
	switch text {
	case "global", "nonlocal", "if", "for", "while", "try", "with", "assert", "raise", "del", "import", "from":
		return true
	}
	return false
}

// The attributes `self.X` that the methods of the class being parsed store (`__static_attributes__`), in order of appearance.
@(thread_local) p_static_attrs: [dynamic]u32

// Is the body of the class statement being parsed (the current token is the `:` after the header) holding a `class` statement?
// Such a class is a run-time class: its nested class cannot be a member of a static class.
p_body_has_class :: proc() -> bool {
	i := p_tok
	if p_tok_kind(i) != .Op || p_tok_text(i) != ":" {
		return false
	}
	i += 1
	if p_tok_kind(i) != .Newline {
		return false
	}
	i += 1
	depth := 0
	stmt_start := true
	seen_defs := make(map[string]bool, 16, context.temp_allocator)
	seen_assigns := make(map[string]bool, 16, context.temp_allocator)
	for p_tok_kind(i) != .Endmarker {
		#partial switch p_tok_kind(i) {
		case .Indent:
			depth += 1
			stmt_start = true
		case .Dedent:
			depth -= 1
			if depth <= 0 {
				return false
			}
			stmt_start = true
		case .Newline:
			stmt_start = true
		case .Op:
			if stmt_start && depth == 1 && p_tok_text(i) == "@" {
				dec_nm := p_tok_text(i + 1) if p_tok_kind(i + 1) == .Name else ""
				is_builtin_dec := (dec_nm == "property" || dec_nm == "staticmethod" || dec_nm == "classmethod") && p_tok_kind(i + 2) == .Newline
				is_prop_acc := p_tok_kind(i + 1) == .Name && p_tok_kind(i + 2) == .Op && p_tok_text(i + 2) == "." &&
					p_tok_kind(i + 3) == .Name && (p_tok_text(i + 3) == "setter" || p_tok_text(i + 3) == "deleter" || p_tok_text(i + 3) == "getter") &&
					p_tok_kind(i + 4) == .Newline
				if !is_builtin_dec && !is_prop_acc {
					return true
				}
			}
			stmt_start = false
		case .Name:
			if (stmt_start && (p_tok_text(i) == "class" || (depth == 1 && rtc_body_stmt_keyword(p_tok_text(i))))) || rtc_marker_name(p_tok_text(i)) {
				return true
			}
			if depth == 1 && p_tok_text(i) == "dir" && p_tok_kind(i + 1) == .Op && p_tok_text(i + 1) == "(" && p_tok_kind(i + 2) == .Op && p_tok_text(i + 2) == ")" {
				return true
			}
			if stmt_start && depth == 1 {
				txt := p_tok_text(i)
				if txt == "def" && p_tok_kind(i + 1) == .Name {
					// A 0-parameter function defined directly in a class body (e.g. Lib/platform.py `_Processor.get_win32()`)
					// is a plain function stored on the class namespace, so promote the class to a runtime class.
					if p_tok_kind(i + 2) == .Op && p_tok_text(i + 2) == "(" && p_tok_kind(i + 3) == .Op && p_tok_text(i + 3) == ")" {
						return true
					}
					fn_name := p_tok_text(i + 1)
					if seen_defs[fn_name] || seen_assigns[fn_name] {
						return true
					}
					seen_defs[fn_name] = true
				} else if p_tok_kind(i + 1) == .Op && p_tok_text(i + 1) == "=" {
					if seen_defs[txt] {
						return true
					}
					seen_assigns[txt] = true
				}
			}
			stmt_start = false
		case:
			stmt_start = false
		}
		i += 1
	}
	return false
}

p_target_binds :: proc(t: u32, name: u32) -> bool {
	if t == 0 {
		return false
	}
	nd := nodes[t]
	#partial switch nd.kind {
	case .Name:
		return nd.a == name
	case .Tuple_Display, .List_Display:
		for item in list_get(nd.a) {
			if p_target_binds(item, name) {
				return true
			}
		}
	case .Starred:
		return p_target_binds(nd.a, name)
	}
	return false
}

p_stmts_bind_name :: proc(stmts: []u32, name: u32) -> bool {
	for s in stmts {
		nd := nodes[s]
		#partial switch nd.kind {
		case .Assign:
			if p_target_binds(nd.a, name) {
				return true
			}
			for other in list_get(nd.c) {
				if p_target_binds(other, name) {
					return true
				}
			}
		case .Ann_Assign:
			if nd.c != 0 && p_target_binds(nd.a, name) {
				return true
			}
		case .Func_Def:
			if nd.a == name {
				return true
			}
		case .Import:
			words := list_get(nd.a)
			for i := 0; i + 1 < len(words); i += 2 {
				bound := words[i + 1]
				if bound == 0 {
					mt := intern_get(words[i])
					dot := strings.index_byte(mt, '.')
					bound = intern(mt[:dot]) if dot >= 0 else words[i]
				}
				if bound == name {
					return true
				}
			}
		case .Import_From:
			words := list_get(nd.c)
			for i := 0; i + 1 < len(words); i += 2 {
				bound := words[i + 1] if words[i + 1] != 0 else words[i]
				if bound == name {
					return true
				}
			}
		case .If:
			if p_stmts_bind_name(list_get(nd.b), name) || p_stmts_bind_name(list_get(nd.c), name) {
				return true
			}
		case .While:
			if p_stmts_bind_name(list_get(nd.b), name) {
				return true
			}
		case .For:
			if p_target_binds(nd.a, name) || p_stmts_bind_name(list_get(nd.c), name) {
				return true
			}
		case .Try:
			if p_stmts_bind_name(list_get(nd.a), name) || p_stmts_bind_name(list_get(nd.c), name) || p_stmts_bind_name(list_get(nd.d), name) {
				return true
			}
			for h in list_get(nd.b) {
				hn := nodes[h]
				if hn.b == name || p_stmts_bind_name(list_get(hn.c), name) {
					return true
				}
			}
		}
	}
	return false
}

// Every base is a class of the static kind, `object` or an unshadowed built-in exception class (so that the class itself can be of the static kind).
p_bases_static :: proc(bases: u32, prior: []u32) -> bool {
	for b in list_get(bases) {
		bn := nodes[b]
		if bn.kind != .Name {
			return false
		}
		if p_static_classes[bn.a] {
			continue
		}
		text := intern_get(bn.a)
		if text != "object" && !ck_is_exc_name(text) {
			return false
		}
		if p_stmts_bind_name(prior, bn.a) {
			return false
		}
	}
	return true
}

rtc_str :: proc(pos: u32, text: string) -> u32 {
	return p_mk(.Str_Lit, pos, intern(text))
}

// The hidden body function of a run-time class (or its lifted copy).
rtc_body_name :: proc(name: u32) -> bool {
	return strings.contains(intern_get(name), "__canopy_cbody")
}

// A run-time class body function returns the namespace of its class: its `__qualname__` entry holds the qualified name the closure
// conversion computed (`f.<locals>.K`, `Outer.Inner`), which is only known once the enclosing scopes are.
rtc_add_qualname :: proc(fn: u32, qual: string) {
	stmts := list_get(nodes[fn].c)
	for s in stmts {
		sn := nodes[s]
		if sn.kind == .Assign && nodes[sn.a].kind == .Subscript {
			sub := nodes[sn.a]
			if nodes[sub.b].kind == .Str_Lit && intern_get(nodes[sub.b].a) == "__qualname__" {
				nodes[s].b = rtc_str(sn.pos, qual)
				return
			}
		}
	}
}

// The hidden variable that holds a run-time class for the zero-argument super() of its methods: it is assigned when the class exists, and only
// the methods of the class read it.
rtc_hidden_cls_var :: proc(var_sym: u32) -> bool {
	name := symbols[var_sym].name
	if shown, mangled := ld_display_names[name]; mangled { // a variable of an imported module carries the module prefix
		name = shown
	}
	return strings.has_prefix(intern_get(name), "__canopy_cls") || rtc_targets[name]
}

// The separator of the qualified name of a def inside the scope sc: a def in a function reads `f.<locals>.g`, a method of a run-time class `K.m`.
cv_qual_sep :: proc(sc: ^Cv_Scope) -> string {
	if !sc.is_lambda && sc.node != 0 {
		name := nodes[sc.node].a
		if cb_body_names[name] || cb_body_names[cdef_target[name]] {
			return "."
		}
	}
	return ".<locals>."
}

// The class statement `class name(bases, kws): body`, whose header has been parsed (the current token is the `:`), as a run-time class.
// decs are the decorator expressions, top to bottom. `name` is the enclosing-scope binding name (mangled when nested); `raw_name` is the class name.
p_rt_class :: proc(out: ^[dynamic]u32, pos: u32, name: u32, raw_name: u32, bases: u32, kws: u32, decs: []u32) {
	id := p_rtc_counter
	p_rtc_counter += 1
	p_rtc_made = true
	text := intern_get(raw_name)
	if rtc_targets == nil {
		rtc_targets = make(map[u32]bool)
	}
	rtc_targets[name] = true
	cls_var := intern(fmt.tprintf("__canopy_cls%d_%s", id, text))
	body_fn := intern(fmt.tprintf("__canopy_cbody%d_%s", id, text))
	prefix := fmt.tprintf("__canopy_cb%d_", id)

	meta: u32
	kw_pairs := make([dynamic]u32, 0, 4, context.temp_allocator)
	kwl := list_get(kws)
	for i := 0; i + 1 < len(kwl); i += 2 {
		if kwl[i] != 0 && intern_get(kwl[i]) == "metaclass" {
			meta = kwl[i + 1]
		} else {
			append(&kw_pairs, kwl[i], kwl[i + 1])
		}
	}
	// a decorator that is a call (a decorator factory) runs before the class body, top down; a name or an attribute is read at the end
	decl := make([dynamic]u32, 0, 4, context.temp_allocator)
	for d in decs {
		if nodes[d].kind == .Call {
			temp := intern(fmt.tprintf("__canopy_dc%d", deco_counter))
			deco_counter += 1
			append(out, node_add(Node{kind = .Assign, pos = pos, a = p_mk(.Name, pos, temp), b = d}))
			append(&decl, p_mk(.Name, pos, temp))
		} else {
			append(&decl, d)
		}
	}

	saved_class, saved_func, saved_cls, saved_used, saved_rt, saved_rt_depth, saved_loops, saved_self, saved_cls_fn :=
		p_in_class, p_in_func, p_cur_class, p_used_super, p_rt_cls, p_rt_depth, p_loops, p_cur_self, p_cls_fn_depth
	p_in_class = false
	p_in_func = true
	p_cur_class = cls_var
	p_used_super = false
	p_rt_cls = cls_var
	p_rt_depth = p_depth + 1
	p_loops = 0
	p_cur_self = 0
	p_cls_fn_depth = 0
	saved_attrs := p_static_attrs
	saved_mangle := p_mangle_prefix
	p_static_attrs = nil
	p_mangle_prefix = p_class_mangle_prefix(raw_name)
	body := p_parse_suite("class definition", pos)
	p_mangle_prefix = saved_mangle
	used_super := p_used_super
	static_attrs := p_static_attrs
	p_static_attrs = saved_attrs
	p_in_class, p_in_func, p_cur_class, p_used_super, p_rt_cls, p_rt_depth, p_loops, p_cur_self, p_cls_fn_depth =
		saved_class, saved_func, saved_cls, saved_used, saved_rt, saved_rt_depth, saved_loops, saved_self, saved_cls_fn

	stmts := make([dynamic]u32, 0, 16, context.temp_allocator)
	append(&stmts, ..list_get(body))
	doc: u32
	if len(stmts) > 0 && nodes[stmts[0]].kind == .Expr_Stmt && nodes[nodes[stmts[0]].a].kind == .Str_Lit {
		doc = nodes[stmts[0]].a
		ordered_remove(&stmts, 0)
	}

	ns_param := intern(fmt.tprintf("__canopy_ns%d", id))
	rn_ns_var = ns_param
	rn_prefix = prefix
	rn_bound = make([dynamic]u32, 0, 8, context.temp_allocator)
	rn_keys = make([dynamic]u32, 0, 8, context.temp_allocator)
	rn_uncond = make([dynamic]u32, 0, 8, context.temp_allocator)
	rn_anns = make([dynamic][2]u32, 0, 4, context.temp_allocator)
	rn_skip = make(map[u32]bool, context.temp_allocator)

	body_out := make([dynamic]u32, 0, len(stmts) + 8, context.temp_allocator)
	first_line, _ := line_col(nodes[decs[0]].pos if len(decs) > 0 else pos)
	append(&body_out, node_add(Node{kind = .Assign, pos = pos, a = rn_ns_sub_node(pos, intern("__module__")), b = p_mk(.Name, pos, u32(Name_Id.Dunder_Name))}))
	append(&body_out, node_add(Node{kind = .Assign, pos = pos, a = rn_ns_sub_node(pos, intern("__qualname__")), b = rtc_str(pos, text)}))
	append(&body_out, node_add(Node{kind = .Assign, pos = pos, a = rn_ns_sub_node(pos, intern("__firstlineno__")), b = p_int_node(pos, i64(first_line))}))
	if doc != 0 && !strip_docstrings {
		append(&body_out, node_add(Node{kind = .Assign, pos = pos, a = rn_ns_sub_node(pos, intern("__doc__")), b = doc}))
	}
	for s in stmts {
		rn_stmt(s, true, &body_out)
	}
	if len(rn_anns) > 0 && !cb_is_bound(rn_keys[:], intern("__annotations__")) {
		ann_pairs := make([dynamic]u32, 0, len(rn_anns) * 2, context.temp_allocator)
		for pair in rn_anns {
			append(&ann_pairs, rtc_str(pos, intern_get(pair[0])), pair[1])
		}
		ann_dict := p_mk(.Dict_Display, pos, list_add(ann_pairs[:]))
		append(&body_out, node_add(Node{kind = .Assign, pos = pos, a = rn_ns_sub_node(pos, intern("__annotations__")), b = ann_dict}))
	}
	// `__static_attributes__`: the sorted names of the attributes the methods store through their first parameter
	names := make([dynamic]string, 0, 4, context.temp_allocator)
	for a in static_attrs {
		attr_text := intern_get(a)
		at := 0
		for at < len(names) && names[at] < attr_text {
			at += 1
		}
		if at < len(names) && names[at] == attr_text {
			continue
		}
		inject_at(&names, at, attr_text)
	}
	name_items := make([dynamic]u32, 0, 4, context.temp_allocator)
	for s in names {
		append(&name_items, rtc_str(pos, s))
	}
	static_tuple := p_mk(.Tuple_Display, pos, list_add(name_items[:]) if len(name_items) > 0 else 0)
	append(&body_out, node_add(Node{kind = .Assign, pos = pos, a = rn_ns_sub_node(pos, intern("__static_attributes__")), b = static_tuple}))
	append(&body_out, p_mk(.Return, pos, p_mk(.Name, pos, ns_param)))

	def_flags: Node_Flags
	if len(decs) > 0 {
		def_flags += {.Decorated}
	}
	def := node_add(Node{kind = .Func_Def, pos = pos, a = body_fn, b = list_add([]u32{ns_param, 0, 0}), c = list_add(body_out[:]), d = 0, flags = def_flags})
	if deco_base == nil {
		deco_base = make(map[u32]string)
		deco_owner = make(map[u32]string)
	}
	deco_base[body_fn] = text
	if cb_body_names == nil {
		cb_body_names = make(map[u32]bool)
	}
	cb_body_names[body_fn] = true
	p_emit_def(out, def)

	// Evaluate bases and keyword values once, prepare winning metaclass + namespace, run body(ns), then construct class.
	base_items := make([dynamic]u32, 0, 4, context.temp_allocator)
	for b in list_get(bases) {
		append(&base_items, b)
	}
	bases_tuple := p_mk(.Tuple_Display, pos, list_add(base_items[:]) if len(base_items) > 0 else 0)
	bases_var := intern(fmt.tprintf("__canopy_bases%d", id))
	append(out, node_add(Node{kind = .Assign, pos = pos, a = p_mk(.Name, pos, bases_var), b = bases_tuple}))

	kw_refs := make([dynamic]u32, 0, len(kw_pairs), context.temp_allocator)
	for i := 0; i + 1 < len(kw_pairs); i += 2 {
		kw_tmp := intern(fmt.tprintf("__canopy_kw%d_%d", id, i / 2))
		append(out, node_add(Node{kind = .Assign, pos = pos, a = p_mk(.Name, pos, kw_tmp), b = kw_pairs[i + 1]}))
		append(&kw_refs, kw_pairs[i], p_mk(.Name, pos, kw_tmp))
	}
	kw_list_ref := list_add(kw_refs[:]) if len(kw_refs) > 0 else 0

	callee := meta if meta != 0 else p_mk(.Name, pos, intern("__canopy_type"))
	prep_var := intern(fmt.tprintf("__canopy_prep%d", id))
	prep_call := p_mk(.Call, pos, p_mk(.Name, pos, intern("__canopy_prepare")), list_add([]u32{callee, rtc_str(pos, text), p_mk(.Name, pos, bases_var)}), kw_list_ref)
	append(out, node_add(Node{kind = .Assign, pos = pos, a = p_mk(.Name, pos, prep_var), b = prep_call}))

	prep_ns := p_mk(.Subscript, pos, p_mk(.Name, pos, prep_var), p_int_node(pos, 1))
	body_call := p_mk(.Call, pos, p_mk(.Name, pos, body_fn), list_add([]u32{prep_ns}))
	append(out, p_mk(.Expr_Stmt, pos, body_call))

	prep_meta := p_mk(.Subscript, pos, p_mk(.Name, pos, prep_var), p_int_node(pos, 0))
	prep_ns2 := p_mk(.Subscript, pos, p_mk(.Name, pos, prep_var), p_int_node(pos, 1))
	prep_bases := p_mk(.Subscript, pos, p_mk(.Name, pos, prep_var), p_int_node(pos, 2))
	kw_refs2 := make([dynamic]u32, 0, len(kw_refs), context.temp_allocator)
	for i := 0; i + 1 < len(kw_refs); i += 2 {
		append(&kw_refs2, kw_refs[i], p_mk(.Name, pos, nodes[kw_refs[i + 1]].a))
	}
	kw_list_ref2 := list_add(kw_refs2[:]) if len(kw_refs2) > 0 else 0
	make_call := p_mk(.Call, pos, prep_meta, list_add([]u32{rtc_str(pos, text), prep_bases, prep_ns2}), kw_list_ref2)
	value := make_call
	if used_super {
		append(out, node_add(Node{kind = .Assign, pos = pos, a = p_mk(.Name, pos, cls_var), b = make_call}))
		value = p_mk(.Name, pos, cls_var)
	}
	for i := len(decl) - 1; i >= 0; i -= 1 {
		value = p_mk(.Call, pos, decl[i], list_add([]u32{value}))
	}
	append(out, node_add(Node{kind = .Assign, pos = pos, a = p_mk(.Name, pos, name), b = value}))
}
