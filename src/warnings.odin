package main

import "core:fmt"
import "core:mem"
import "core:strings"

// Compile-time warnings (docs/DESIGN.md "Warnings"). The warning analysis is a read-only pass over the
// source AST that runs after the checker accepted the program and before the emitter runs; it never
// changes a node's type or the generated C. Its warning types are the annotation-level types the
// program wrote down (a union/optional keeps its members, containers keep their type arguments),
// not the checker's implementation types (which collapse containers and unions to Value).

Warn_Options :: struct {
	off:   bool, // -w
	error: bool, // -Werror
	mixed: bool, // -Wmixed
}

w_warn_options: Warn_Options

W_Kind :: enum u8 {
	Unknown,
	None,
	Bool,
	Int,
	Float,
	Str,
	List,
	Dict,
	Tuple,
	Set,
	Instance,
	Class_Obj,
	Type_Obj,
	Union,
}

WType :: struct {
	kind:     W_Kind,
	cls:      u32, // class id for Instance / Class_Obj
	elem:     ^WType, // List / Set element, Tuple variadic element
	key:      ^WType, // Dict key
	val:      ^WType, // Dict value
	items:    []^WType, // Tuple fixed items, Union members
	variadic: bool,
	loose:    bool, // an Unknown value whose container element was widened
	alias:    ^WType, // container shape behind a widened Value expression
	meta_label: string, // declaration label for a container-shape warning
	meta_pos:   u32,
	meta_decl:  ^WType, // declared type at this container position
	meta_param_display: string,
	meta_param: bool,
}

W_Origin_Kind :: enum u8 {
	None,
	Annotation,
	Param,
	Return,
}

W_Origin :: struct {
	kind:          W_Origin_Kind,
	pos:           u32,
	param_display: string, // "age: int" for Param
}

W_Param :: struct {
	name:        u32,
	ann:         ^WType, // nil when unannotated
	ann_pos:     u32,
	has_default: bool,
}

W_Func :: struct {
	node:      u32,
	name:      u32,
	label:     string, // "f", "C.m", "C.__init__"
	is_method: bool,
	class_id:  int, // -1 for a module function
	params:    []W_Param,
	ret:       ^WType, // nil when unannotated
	ret_pos:   u32,
	ret_ann:   bool,
}

W_Func_State :: struct {
	sig:          ^W_Func,
	label:        string,
	returns:      [dynamic]^WType,
	mixed_warned: bool,
}

W_Var :: struct {
	name:         u32,
	label:        string, // "variable 'x'" for the mixed hint
	decl_label:   string, // "x" or "parameter 'x'" in an annotation-conflict message
	wtype:        ^WType,
	declared:     bool,
	is_param:     bool,
	origin:       W_Origin,
	seen:         [dynamic]^WType,
	mixed_warned: bool,
	widened:      bool,
	tainted:      bool,
	container_alias: ^WType,
	owner:        u32,
}

W_Field :: struct {
	cid:          int,
	name:         u32,
	label:        string, // "Person.age"
	wtype:        ^WType,
	declared:     bool,
	origin:       W_Origin,
	seen:         [dynamic]^WType,
	mixed_warned: bool,
	widened:      bool,
	tainted:      bool,
	container_alias: ^WType,
}

W_Scope :: struct {
	vars: map[u32]^W_Var,
	owner: u32,
}

W_Method_Node :: struct {
	node: u32,
	cid:  int,
}

W_Diag_Kind :: enum u8 {
	Annotation,
	Mixed,
}

W_Diag :: struct {
	pos:     u32,
	kind:    W_Diag_Kind,
	message: string,
}

wn_unknown:  ^WType
wn_none:     ^WType
wn_bool:     ^WType
wn_int:      ^WType
wn_float:    ^WType
wn_str:      ^WType
wn_type_obj: ^WType
wn_loose:    ^WType

w_class_ids:      map[u32]int
w_class_inst:     map[int]^WType
w_class_obj:      map[int]^WType
w_funcs:          map[u32]^W_Func
w_func_dup:       map[u32]bool
w_func_of_node:   map[u32]^W_Func
w_methods:        map[u64]^W_Func
w_method_of_node: map[u32]^W_Func
w_fields:         map[u64]^W_Field
w_scopes:         [dynamic]^W_Scope
w_module_scope:   ^W_Scope
w_cache:          []^WType
w_diags:          [dynamic]W_Diag
w_diag_keys:      map[u64]bool
w_math_aliases:   map[u32]bool    // module name or alias bound to `math`
w_math_consts:    map[u32]bool    // name imported from `math` as a float constant
w_math_fns:       map[u32]Math_Fn // name imported from `math` as a function
w_plan_var_width: map[u32]bool // variable target position: assignment needs a Value slot
w_plan_arg_width: map[u32]bool // argument position: call needs a Value parameter copy
w_plan_ret_width: map[u32]bool // Return statement position: return needs a Value return slot
w_uf:              map[^WType]^WType // union-find parent of aliased container shapes
w_loose_roots:     map[^WType]bool // canonical container shape: element type is no longer trustworthy
w_persistent_shapes: map[^WType]bool // container shapes owned by cached annotations
w_anno_cache:      []^WType // annotation node -> shape (persists over fixpoint rounds)
w_var_widened:     map[u64]bool // (scope owner, name) -> declared variable widened to Value
w_var_tainted:     map[u64]bool // (scope owner, name) -> untyped variable received a loose value
w_field_widened:   map[u64]bool // field key -> declared field widened to Value
w_field_tainted:   map[u64]bool // field key -> untyped field received a loose value
w_func_return_value: map[u32]bool // Func_Def position -> every call's checker return type is Value
w_func_ret_loose:  map[u32]bool // Func_Def position -> the function can return a contradicting/unknown value
w_analysis_changed: bool
w_module_nodes:   [dynamic]u32
w_method_nodes:   [dynamic]W_Method_Node
w_cur_state:      ^W_Func_State
w_init_id:        u32

w_field_key :: proc(cid: int, name: u32) -> u64 {
	return u64(u32(cid)) << 32 | u64(name)
}

w_hidden :: proc(name: u32) -> bool {
	text := intern_get(name)
	return strings.has_prefix(text, "__canopy_d") || text == "__canopy_unpack" ||
		strings.has_prefix(text, "__canopy_ns") || strings.has_prefix(text, "__canopy_prep") ||
		strings.has_prefix(text, "__canopy_bases") || strings.has_prefix(text, "__canopy_kw") ||
		strings.has_prefix(text, "__canopy_modobj_") || strings.has_prefix(text, "__canopy_getmod_") ||
		strings.has_prefix(text, "__canopy_natmod_") || text == "__canopy_m"
}

w_attr_name_pos :: proc(node: u32) -> u32 {
	nd := nodes[node]
	if nd.kind != .Attribute {
		return nd.pos
	}
	n_toks := len(tokens)
	if source_is_combined || n_toks == 0 {
		return nd.pos
	}
	obj := nd.a
	start := nd.pos
	if obj != 0 {
		start = nodes[obj].pos
		if nodes[obj].kind == .Attribute {
			start = w_attr_name_pos(obj) + u32(len(intern_get(nodes[obj].b)))
		}
	}
	if start > tokens.start[n_toks - 1] {
		return nd.pos
	}
	name := intern_get(nd.b)
	// Binary search for first token with tokens.start[i] >= start.
	lo, hi := 0, n_toks - 1
	for lo < hi {
		mid := lo + (hi - lo) / 2
		if tokens.start[mid] < start {
			lo = mid + 1
		} else {
			hi = mid
		}
	}
	for i := lo; i + 1 < n_toks; i += 1 {
		if tokens.kind[i] == .Op && token_text(i) == "." && tokens.kind[i + 1] == .Name && token_text(i + 1) == name {
			return tokens.start[i + 1]
		}
	}
	return nd.pos
}

w_line_of :: proc(pos: u32) -> int {
	line, _ := line_col(pos)
	return line
}

w_new_type :: proc(kind: W_Kind) -> ^WType {
	t := new(WType)
	t.kind = kind
	return t
}

w_instance_type :: proc(cid: int) -> ^WType {
	if t, ok := w_class_inst[cid]; ok {
		return t
	}
	t := w_new_type(.Instance)
	t.cls = u32(cid)
	w_class_inst[cid] = t
	return t
}

w_class_obj_type :: proc(cid: int) -> ^WType {
	if t, ok := w_class_obj[cid]; ok {
		return t
	}
	t := w_new_type(.Class_Obj)
	t.cls = u32(cid)
	w_class_obj[cid] = t
	return t
}

w_list_type :: proc(elem: ^WType) -> ^WType {
	t := w_new_type(.List)
	t.elem = elem
	return t
}

w_set_type :: proc(elem: ^WType) -> ^WType {
	t := w_new_type(.Set)
	t.elem = elem
	return t
}

w_dict_type :: proc(key, val: ^WType) -> ^WType {
	t := w_new_type(.Dict)
	t.key = key
	t.val = val
	return t
}

w_tuple_type :: proc(items: []^WType, variadic: bool) -> ^WType {
	t := w_new_type(.Tuple)
	t.items = items
	t.variadic = variadic
	if variadic && len(items) == 1 {
		t.elem = items[0]
	}
	return t
}

w_scope_key :: proc(owner: u32, name: u32) -> u64 {
	return u64(owner) << 32 | u64(name)
}

w_is_container_kind :: proc(k: W_Kind) -> bool {
	return k == .List || k == .Dict || k == .Tuple || k == .Set
}

w_uf_find :: proc(t: ^WType) -> ^WType {
	if t == nil {
		return nil
	}
	cur := t
	for {
		parent, ok := w_uf[cur]
		if !ok || parent == cur {
			break
		}
		cur = parent
	}
	p := t
	for p != cur {
		next, ok := w_uf[p]
		if !ok {
			break
		}
		w_uf[p] = cur
		p = next
	}
	return cur
}

w_mark_persistent :: proc(t: ^WType) {
	if t == nil {
		return
	}
	if !w_is_container_kind(t.kind) && t.kind != .Union {
		return
	}
	if t.kind == .Union {
		for m in t.items {
			w_mark_persistent(m)
		}
		return
	}
	if w_persistent_shapes[t] {
		return
	}
	w_persistent_shapes[t] = true
	w_mark_persistent(t.elem)
	w_mark_persistent(t.key)
	w_mark_persistent(t.val)
	for it in t.items {
		w_mark_persistent(it)
	}
}

w_mark_loose :: proc(t: ^WType) {
	if t == nil {
		return
	}
	u := t
	if u.kind == .Unknown && u.alias != nil {
		u = u.alias
	}
	if !w_is_container_kind(u.kind) {
		return
	}
	r := w_uf_find(u)
	if r == nil {
		return
	}
	if !w_loose_roots[r] {
		w_loose_roots[r] = true
		if w_persistent_shapes[r] {
			w_analysis_changed = true
		}
	}
}

w_uf_union :: proc(a, b: ^WType) {
	if a == nil || b == nil {
		return
	}
	ra := w_uf_find(a)
	rb := w_uf_find(b)
	if ra == nil || rb == nil || ra == rb {
		return
	}
	pa := w_persistent_shapes[ra]
	pb := w_persistent_shapes[rb]
	root, child := ra, rb
	if !pa && pb {
		root, child = rb, ra
	}
	loose := w_loose_roots[ra] || w_loose_roots[rb]
	w_uf[child] = root
	if loose && !w_loose_roots[root] {
		w_loose_roots[root] = true
		if w_persistent_shapes[root] {
			w_analysis_changed = true
		}
	}
	if pa && pb {
		w_analysis_changed = true
	}
}

w_alias_union :: proc(a, b: ^WType) {
	if a == nil || b == nil || a == b {
		return
	}
	if (a.kind == .Unknown && !a.loose) || (b.kind == .Unknown && !b.loose) {
		return
	}
	if a.kind != b.kind {
		if w_is_container_kind(a.kind) {
			w_mark_loose(a)
		}
		if w_is_container_kind(b.kind) {
			w_mark_loose(b)
		}
		return
	}
	if !w_is_container_kind(a.kind) {
		return
	}
	w_uf_union(a, b)
	switch a.kind {
	case .List, .Set:
		if a.elem == nil || b.elem == nil ||
		   (a.elem.kind == .Unknown && !a.elem.loose) || (b.elem.kind == .Unknown && !b.elem.loose) {
			// A missing / Unknown element type is open, not a contradiction.
		} else if w_is_container_kind(a.elem.kind) || w_is_container_kind(b.elem.kind) {
			if w_compatible(a.elem, b.elem, true) {
				w_alias_union(a.elem, b.elem)
			} else if w_is_container_kind(a.elem.kind) && w_is_container_kind(b.elem.kind) {
				w_alias_union(a.elem, b.elem)
			} else {
				w_mark_loose(a)
				w_mark_loose(b)
			}
		} else if !w_compatible(a.elem, b.elem, true) {
			w_mark_loose(a)
			w_mark_loose(b)
		}
	case .Dict:
		if a.key != nil && b.key != nil {
			if (a.key.kind == .Unknown && !a.key.loose) || (b.key.kind == .Unknown && !b.key.loose) {
				// open
			} else if w_is_container_kind(a.key.kind) || w_is_container_kind(b.key.kind) {
				if w_compatible(a.key, b.key, true) || (w_is_container_kind(a.key.kind) && w_is_container_kind(b.key.kind)) {
					w_alias_union(a.key, b.key)
				} else {
					w_mark_loose(a)
					w_mark_loose(b)
				}
			} else if !w_compatible(a.key, b.key, true) {
				w_mark_loose(a)
				w_mark_loose(b)
			}
		}
		if a.val != nil && b.val != nil {
			if (a.val.kind == .Unknown && !a.val.loose) || (b.val.kind == .Unknown && !b.val.loose) {
				// open
			} else if w_is_container_kind(a.val.kind) || w_is_container_kind(b.val.kind) {
				if w_compatible(a.val, b.val, true) || (w_is_container_kind(a.val.kind) && w_is_container_kind(b.val.kind)) {
					w_alias_union(a.val, b.val)
				} else {
					w_mark_loose(a)
					w_mark_loose(b)
				}
			} else if !w_compatible(a.val, b.val, true) {
				w_mark_loose(a)
				w_mark_loose(b)
			}
		}
	case .Tuple:
		if a.variadic && b.variadic {
			if a.elem != nil && b.elem != nil {
				if (a.elem.kind == .Unknown && !a.elem.loose) || (b.elem.kind == .Unknown && !b.elem.loose) {
					return
				}
				if w_is_container_kind(a.elem.kind) || w_is_container_kind(b.elem.kind) {
					w_alias_union(a.elem, b.elem)
				} else if !w_compatible(a.elem, b.elem, true) {
					w_mark_loose(a)
					w_mark_loose(b)
				}
			}
		} else if a.variadic && b.elem != nil {
			for it in b.items {
				if (a.elem.kind == .Unknown && !a.elem.loose) || it == nil || (it.kind == .Unknown && !it.loose) {
					continue
				}
				if w_is_container_kind(a.elem.kind) || w_is_container_kind(it.kind) {
					w_alias_union(a.elem, it)
				} else if !w_compatible(a.elem, it, true) {
					w_mark_loose(a)
					w_mark_loose(b)
				}
			}
		} else if b.variadic && a.elem != nil {
			for it in a.items {
				if (b.elem.kind == .Unknown && !b.elem.loose) || it == nil || (it.kind == .Unknown && !it.loose) {
					continue
				}
				if w_is_container_kind(b.elem.kind) || w_is_container_kind(it.kind) {
					w_alias_union(b.elem, it)
				} else if !w_compatible(b.elem, it, true) {
					w_mark_loose(a)
					w_mark_loose(b)
				}
			}
		} else if !a.variadic && !b.variadic && len(a.items) == len(b.items) {
			for it, i in a.items {
				ot := b.items[i]
				if it == nil || ot == nil || (it.kind == .Unknown && !it.loose) || (ot.kind == .Unknown && !ot.loose) {
					continue
				}
				if w_is_container_kind(it.kind) || w_is_container_kind(ot.kind) {
					w_alias_union(it, ot)
				} else if !w_compatible(it, ot, true) {
					w_mark_loose(a)
					w_mark_loose(b)
				}
			}
		} else if len(a.items) != 0 || len(b.items) != 0 {
			w_mark_loose(a)
			w_mark_loose(b)
		}
	case .Unknown, .None, .Bool, .Int, .Float, .Str, .Instance, .Class_Obj, .Type_Obj, .Union:
	}
}

w_shape_loose :: proc(t: ^WType) -> bool {
	if t == nil {
		return false
	}
	r := w_uf_find(t)
	if r == nil {
		return false
	}
	return w_loose_roots[r]
}

w_eff_elem :: proc(t: ^WType) -> ^WType {
	if t == nil {
		return wn_loose
	}
	if w_shape_loose(t) {
		return wn_loose
	}
	if t.elem != nil {
		return t.elem
	}
	return wn_unknown
}

w_eff_key :: proc(t: ^WType) -> ^WType {
	if t == nil {
		return wn_loose
	}
	if w_shape_loose(t) {
		return wn_loose
	}
	if t.key != nil {
		return t.key
	}
	return wn_unknown
}

w_eff_val :: proc(t: ^WType) -> ^WType {
	if t == nil {
		return wn_loose
	}
	if w_shape_loose(t) {
		return wn_loose
	}
	if t.val != nil {
		return t.val
	}
	return wn_unknown
}

w_loose_alias :: proc(alias: ^WType) -> ^WType {
	if alias == nil {
		return wn_loose
	}
	t := w_new_type(.Unknown)
	t.loose = true
	t.alias = alias
	return t
}

w_value_alias_shape :: proc(t: ^WType) -> ^WType {
	if t == nil {
		return nil
	}
	if w_is_container_kind(t.kind) {
		return t
	}
	if t.kind == .Unknown && t.alias != nil {
		return t.alias
	}
	return nil
}

w_is_loose_value :: proc(t: ^WType) -> bool {
	return t != nil && t.loose
}

w_set_shape_meta_rec :: proc(t: ^WType, label: string, pos: u32, decl_type: ^WType, param_display: string, is_param: bool, overwrite: bool) {
	if t == nil {
		return
	}
	if t.kind == .Union {
		for m in t.items {
			w_set_shape_meta_rec(m, label, pos, decl_type, param_display, is_param, overwrite)
		}
		return
	}
	if !w_is_container_kind(t.kind) {
		return
	}
	if overwrite || t.meta_label == "" {
		t.meta_label = label
		t.meta_pos = pos
		t.meta_decl = decl_type
		t.meta_param_display = param_display
		t.meta_param = is_param
	}
	w_set_shape_meta_rec(t.elem, label, pos, decl_type, param_display, is_param, overwrite)
	w_set_shape_meta_rec(t.key, label, pos, decl_type, param_display, is_param, overwrite)
	w_set_shape_meta_rec(t.val, label, pos, decl_type, param_display, is_param, overwrite)
	for it in t.items {
		w_set_shape_meta_rec(it, label, pos, decl_type, param_display, is_param, overwrite)
	}
}

w_set_shape_meta :: proc(t: ^WType, label: string, pos: u32, param_display: string, is_param: bool, overwrite := false) {
	w_set_shape_meta_rec(t, label, pos, t, param_display, is_param, overwrite)
}

w_note_plan :: proc(m: ^map[u32]bool, pos: u32) {
	if !m[pos] {
		m[pos] = true
		w_analysis_changed = true
	}
}

w_note_flag :: proc(m: ^map[u32]bool, pos: u32) {
	if !m[pos] {
		m[pos] = true
		w_analysis_changed = true
	}
}

w_container_conflict :: proc(shape: ^WType, value: ^WType, pos: u32, action: string) {
	if shape == nil || shape.meta_label == "" {
		return
	}
	decl := shape.meta_decl
	if decl == nil {
		decl = shape
	}
	origin := W_Origin{
		kind = .Param if shape.meta_param else .Annotation,
		pos = shape.meta_pos,
		param_display = shape.meta_param_display,
	}
	desc := w_origin_desc(origin, shape.meta_label, decl)
	w_add_diag(pos, .Annotation, "%s, but %s is %s here [-Wannotation]", desc, w_type_name(value), action)
}

w_receiver_shape :: proc(t: ^WType) -> ^WType {
	if t == nil {
		return nil
	}
	if w_is_container_kind(t.kind) {
		return t
	}
	if t.kind == .Unknown && t.alias != nil && w_is_container_kind(t.alias.kind) {
		return t.alias
	}
	return nil
}

w_container_store_value :: proc(container_shape: ^WType, target_shape: ^WType, value: ^WType, pos: u32, action: string) {
	if container_shape == nil || target_shape == nil || value == nil {
		return
	}
	if target_shape.kind == .Unknown || target_shape.kind == .Union {
		// An open element type (bare list, alias of an untyped container) cannot prove the value fits;
		// a Union element accepts its members and warns on anything else.
		if target_shape.kind == .Union && value.kind != .Unknown && !w_compatible(target_shape, value, true) {
			w_container_conflict(container_shape, value, pos, action)
		}
		if target_shape.kind == .Unknown || value.kind == .Unknown || value.kind == .Union || value.loose ||
		   (target_shape.kind == .Union && !w_compatible(target_shape, value, true)) {
			w_mark_loose(container_shape)
		}
		return
	}
	if value.kind == .Unknown || value.kind == .Union {
		w_mark_loose(container_shape)
		return
	}
	if w_compatible(target_shape, value, false) {
		if w_is_container_kind(target_shape.kind) && w_is_container_kind(value.kind) {
			w_alias_union(target_shape, value)
		} else if value.loose {
			w_mark_loose(container_shape)
		}
		return
	}
	w_container_conflict(container_shape, value, pos, action)
	w_mark_loose(container_shape)
}

w_check_container_method :: proc(rshape: ^WType, name_text: string, nd: Node) {
	args := list_get(nd.b)
	#partial switch rshape.kind {
	case .List:
		switch name_text {
		case "append":
			if len(args) >= 1 {
				v := args[0]
				w_container_store_value(rshape, rshape.elem, w_expr(v), nodes[v].pos, "appended")
			}
		case "insert":
			if len(args) >= 2 {
				v := args[1]
				w_container_store_value(rshape, rshape.elem, w_expr(v), nodes[v].pos, "inserted")
			}
		case "extend":
			if len(args) >= 1 {
				a := args[0]
				el := w_iter_elem(w_expr(a))
				w_container_store_value(rshape, rshape.elem, el, nodes[a].pos, "added")
			}
		}
	case .Dict:
		switch name_text {
		case "setdefault":
			if len(args) >= 1 {
				k := args[0]
				w_container_store_value(rshape, rshape.key, w_expr(k), nodes[k].pos, "used as a key")
				val_pos := nodes[k].pos
				val: ^WType = wn_none
				if len(args) >= 2 {
					v := args[1]
					val = w_expr(v)
					val_pos = nodes[v].pos
				}
				w_container_store_value(rshape, rshape.val, val, val_pos, "stored")
			}
		case "update":
			if len(args) >= 1 {
				a := args[0]
				at := w_expr(a)
				if at != nil && at.kind == .Dict {
					if w_shape_loose(at) {
						w_mark_loose(rshape)
					} else {
						if at.key != nil {
							w_container_store_value(rshape, rshape.key, at.key, nodes[a].pos, "used as a key")
						}
						if at.val != nil {
							w_container_store_value(rshape, rshape.val, at.val, nodes[a].pos, "stored")
						}
					}
				} else {
					w_mark_loose(rshape)
				}
			}
			kws := list_get(nd.c)
			for i := 0; i + 1 < len(kws); i += 2 {
				v := kws[i + 1]
				w_container_store_value(rshape, rshape.key, wn_str, nodes[v].pos, "used as a key")
				w_container_store_value(rshape, rshape.val, w_expr(v), nodes[v].pos, "stored")
			}
		}
	case .Set:
		switch name_text {
		case "add":
			if len(args) >= 1 {
				v := args[0]
				w_container_store_value(rshape, rshape.elem, w_expr(v), nodes[v].pos, "added")
			}
		case "update":
			for a in args {
				el := w_iter_elem(w_expr(a))
				w_container_store_value(rshape, rshape.elem, el, nodes[a].pos, "added")
			}
		}
	case .Tuple:
	}
}

w_aug_container_check :: proc(op: Op, target_shape: ^WType, vt: ^WType, pos: u32) -> bool {
	if target_shape == nil || vt == nil {
		return false
	}
	if op == .Add && target_shape.kind == .List {
		el := w_iter_elem(vt)
		w_container_store_value(target_shape, target_shape.elem, el, pos, "added")
		return true
	}
	if op == .Bit_Or && target_shape.kind == .Set {
		el := w_iter_elem(vt)
		w_container_store_value(target_shape, target_shape.elem, el, pos, "added")
		return true
	}
	return false
}

w_type_equal :: proc(a, b: ^WType) -> bool {
	if a == b {
		return true
	}
	if a == nil || b == nil {
		return false
	}
	if a.kind != b.kind {
		return false
	}
	#partial switch a.kind {
	case .Unknown, .None, .Bool, .Int, .Float, .Str, .Type_Obj:
		return true
	case .Instance, .Class_Obj:
		return a.cls == b.cls
	case .List, .Set:
		return w_type_equal(a.elem, b.elem)
	case .Dict:
		return w_type_equal(a.key, b.key) && w_type_equal(a.val, b.val)
	case .Tuple:
		if a.variadic != b.variadic || len(a.items) != len(b.items) {
			return false
		}
		for it, i in a.items {
			if !w_type_equal(it, b.items[i]) {
				return false
			}
		}
		return true
	case .Union:
		if len(a.items) != len(b.items) {
			return false
		}
		for it, i in a.items {
			if !w_type_equal(it, b.items[i]) {
				return false
			}
		}
		return true
	}
	return false
}

// Union of two types. Unknown (Any) absorbs; unions are flattened and deduplicated.
w_union2 :: proc(a, b: ^WType) -> ^WType {
	if a == nil {
		return b
	}
	if b == nil {
		return a
	}
	if a.kind == .Unknown || b.kind == .Unknown {
		if (a.kind == .Unknown && a.loose) || (b.kind == .Unknown && b.loose) {
			return wn_loose
		}
		return wn_unknown
	}
	if w_type_equal(a, b) {
		return a
	}
	tmp := make([dynamic]^WType, 0, 4, context.temp_allocator)
	if a.kind == .Union {
		for m in a.items {
			append(&tmp, m)
		}
	} else {
		append(&tmp, a)
	}
	if b.kind == .Union {
		for m in b.items {
			dup := false
			for e in tmp {
				if w_type_equal(e, m) {
					dup = true
				}
			}
			if !dup {
				append(&tmp, m)
			}
		}
	} else {
		dup := false
		for e in tmp {
			if w_type_equal(e, b) {
				dup = true
			}
		}
		if !dup {
			append(&tmp, b)
		}
	}
	if len(tmp) == 1 {
		return tmp[0]
	}
	items := make([]^WType, len(tmp), context.allocator)
	copy(items, tmp[:])
	t := w_new_type(.Union)
	t.items = items
	return t
}

w_union_list :: proc(list: []^WType) -> ^WType {
	if len(list) == 0 {
		return wn_unknown
	}
	res := list[0]
	for i in 1 ..< len(list) {
		res = w_union2(res, list[i])
	}
	return res
}

// Join of element types in a display: Unknown elements (Any) are ignored so one bad element is not lost.
w_join_known :: proc(list: []^WType) -> ^WType {
	res: ^WType = nil
	had_loose := false
	for t in list {
		if t == nil {
			continue
		}
		if t.kind == .Unknown {
			if t.loose {
				had_loose = true
			}
			continue
		}
		if res == nil {
			res = t
		} else {
			res = w_union2(res, t)
		}
	}
	if had_loose {
		return wn_loose
	}
	if res == nil {
		return wn_unknown
	}
	return res
}

w_type_name :: proc(t: ^WType) -> string {
	if t == nil {
		return "Any"
	}
	#partial switch t.kind {
	case .Unknown:
		return "Any"
	case .None:
		return "None"
	case .Bool:
		return "bool"
	case .Int:
		return "int"
	case .Float:
		return "float"
	case .Str:
		return "str"
	case .List:
		if t.elem == nil || t.elem.kind == .Unknown {
			return "list"
		}
		return fmt.aprintf("list[%s]", w_type_name(t.elem))
	case .Dict:
		if t.key == nil || t.key.kind == .Unknown || t.val == nil || t.val.kind == .Unknown {
			return "dict"
		}
		return fmt.aprintf("dict[%s, %s]", w_type_name(t.key), w_type_name(t.val))
	case .Tuple:
		if t.variadic {
			return fmt.aprintf("tuple[%s, ...]", w_type_name(t.elem))
		}
		if len(t.items) == 0 {
			return "tuple"
		}
		s := "tuple["
		for it, i in t.items {
			if i > 0 {
				s = fmt.aprintf("%s, ", s)
			}
			s = fmt.aprintf("%s%s", s, w_type_name(it))
		}
		return fmt.aprintf("%s]", s)
	case .Set:
		if t.elem == nil || t.elem.kind == .Unknown {
			return "set"
		}
		return fmt.aprintf("set[%s]", w_type_name(t.elem))
	case .Instance, .Class_Obj:
		if int(t.cls) < len(classes) {
			return intern_get(classes[t.cls].display_name)
		}
		return "object"
	case .Type_Obj:
		return "type"
	case .Union:
		if len(t.items) == 2 {
			if t.items[0].kind == .None {
				return fmt.aprintf("Optional[%s]", w_type_name(t.items[1]))
			}
			if t.items[1].kind == .None {
				return fmt.aprintf("Optional[%s]", w_type_name(t.items[0]))
			}
		}
		s := "Union["
		for it, i in t.items {
			if i > 0 {
				s = fmt.aprintf("%s, ", s)
			}
			s = fmt.aprintf("%s%s", s, w_type_name(it))
		}
		return fmt.aprintf("%s]", s)
	}
	return "Any"
}

w_is_numeric :: proc(t: ^WType) -> bool {
	if t == nil {
		return false
	}
	return t.kind == .Bool || t.kind == .Int || t.kind == .Float
}

// Does `value` fit `target`? `check_union` is false at a declared place (a source Optional/Union is
// conservatively accepted because flow narrowing is not modelled) and true inside container elements
// (a display whose elements have different types must fit the declared element type).
w_compatible :: proc(target, value: ^WType, check_union: bool) -> bool {
	if target == nil || value == nil {
		return true
	}
	if target.kind == .Unknown || value.kind == .Unknown {
		return true
	}
	if value.kind == .Union {
		if !check_union {
			return true
		}
		for m in value.items {
			if !w_compatible(target, m, true) {
				return false
			}
		}
		return true
	}
	if target.kind == .Union {
		for m in target.items {
			if w_compatible(m, value, true) {
				return true
			}
		}
		return false
	}
	#partial switch target.kind {
	case .None:
		return value.kind == .None
	case .Bool:
		return value.kind == .Bool
	case .Int:
		return value.kind == .Int || value.kind == .Bool
	case .Float:
		return value.kind == .Float || value.kind == .Int || value.kind == .Bool
	case .Str:
		return value.kind == .Str
	case .Instance:
		return value.kind == .Instance && value.cls == target.cls
	case .Class_Obj:
		return value.kind == .Class_Obj && value.cls == target.cls
	case .Type_Obj:
		return value.kind == .Type_Obj
	case .List:
		if value.kind != .List {
			return false
		}
		if target.elem == nil || target.elem.kind == .Unknown || value.elem == nil {
			return true
		}
		return w_compatible(target.elem, value.elem, true)
	case .Set:
		if value.kind != .Set {
			return false
		}
		if target.elem == nil || target.elem.kind == .Unknown || value.elem == nil {
			return true
		}
		return w_compatible(target.elem, value.elem, true)
	case .Dict:
		if value.kind != .Dict {
			return false
		}
		if target.key != nil && target.key.kind != .Unknown && value.key != nil {
			if !w_compatible(target.key, value.key, true) {
				return false
			}
		}
		if target.val != nil && target.val.kind != .Unknown && value.val != nil {
			if !w_compatible(target.val, value.val, true) {
				return false
			}
		}
		return true
	case .Tuple:
		if value.kind != .Tuple {
			return false
		}
		if target.variadic {
			if target.elem == nil || target.elem.kind == .Unknown {
				return true
			}
			if value.variadic {
				if value.elem == nil {
					return true
				}
				return w_compatible(target.elem, value.elem, true)
			}
			for it in value.items {
				if !w_compatible(target.elem, it, true) {
					return false
				}
			}
			return true
		}
		if value.variadic {
			return true
		}
		if len(target.items) != len(value.items) {
			return false
		}
		for it, i in target.items {
			if !w_compatible(it, value.items[i], true) {
				return false
			}
		}
		return true
	case .Unknown, .Union:
		return true
	}
	return true
}

w_annotation :: proc(n: u32) -> ^WType {
	if n == 0 {
		return wn_unknown
	}
	if int(n) < len(w_anno_cache) {
		if cached := w_anno_cache[n]; cached != nil {
			return cached
		}
	}
	t := w_annotation_build(n)
	if int(n) < len(w_anno_cache) {
		w_anno_cache[n] = t
	}
	w_mark_persistent(t)
	return t
}

w_annotation_build :: proc(n: u32) -> ^WType {
	if n == 0 {
		return wn_unknown
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .None_Lit:
		return wn_none
	case .Name:
		text := intern_get(nd.a)
		switch text {
		case "int":
			return wn_int
		case "float":
			return wn_float
		case "bool":
			return wn_bool
		case "str":
			return wn_str
		case "list":
			return w_list_type(wn_unknown)
		case "dict":
			return w_dict_type(wn_unknown, wn_unknown)
		case "tuple":
			return w_tuple_type(nil, false)
		case "set", "frozenset":
			return w_set_type(wn_unknown)
		}
		if cid, ok := w_class_ids[nd.a]; ok {
			if classes[cid].dyn {
				return wn_unknown
			}
			return w_instance_type(cid)
		}
		return wn_unknown
	case .Subscript:
		obj := nodes[nd.a]
		name := ""
		if obj.kind == .Name {
			if disp, ok := ld_display_names[obj.a]; ok {
				name = intern_get(disp)
			} else {
				name = intern_get(obj.a)
			}
		} else if obj.kind == .Attribute {
			attr := intern_get(obj.b)
			if attr == "Union" || attr == "Optional" {
				name = attr
			}
		}
		if name == "" {
			return wn_unknown
		}
		args: []u32
		if nodes[nd.b].kind == .Tuple_Display {
			args = list_get(nodes[nd.b].a)
		} else {
			one := make([]u32, 1, context.temp_allocator)
			one[0] = nd.b
			args = one
		}
		switch name {
		case "list":
			if len(args) == 1 {
				return w_list_type(w_annotation(args[0]))
			}
		case "dict":
			if len(args) == 2 {
				return w_dict_type(w_annotation(args[0]), w_annotation(args[1]))
			}
		case "tuple":
			if len(args) >= 1 {
				last := nodes[args[len(args) - 1]]
				if last.kind == .Ellipsis_Lit && len(args) == 2 {
					one := make([]^WType, 1, context.allocator)
					one[0] = w_annotation(args[0])
					return w_tuple_type(one, true)
				}
				items := make([]^WType, len(args), context.allocator)
				for a, i in args {
					items[i] = w_annotation(a)
				}
				return w_tuple_type(items, false)
			}
		case "set", "frozenset":
			if len(args) == 1 {
				return w_set_type(w_annotation(args[0]))
			}
		case "Union":
			members := make([dynamic]^WType, 0, len(args), context.temp_allocator)
			for a in args {
				append(&members, w_annotation(a))
			}
			return w_union_list(members[:])
		case "Optional":
			if len(args) == 1 {
				return w_union2(w_annotation(args[0]), wn_none)
			}
		}
	case .Binary:
		if nd.op == .Bit_Or {
			return w_union2(w_annotation(nd.a), w_annotation(nd.b))
		}
	}
	return wn_unknown
}

// ---------------------------------------------------------------------------
// Warnings storage and output
// ---------------------------------------------------------------------------

w_add_diag :: proc(pos: u32, kind: W_Diag_Kind, format: string, args: ..any) {
	key := (u64(pos) << 4) | u64(kind)
	if w_diag_keys[key] {
		return
	}
	w_diag_keys[key] = true
	append(&w_diags, W_Diag{pos = pos, kind = kind, message = fmt.aprintf(format, ..args)})
}

w_origin_desc :: proc(origin: W_Origin, slot_label: string, slot_type: ^WType) -> string {
	line := w_line_of(origin.pos)
	switch origin.kind {
	case .Param:
		return fmt.aprintf("%s is %s (from parameter '%s' at line %d)", slot_label, w_type_name(slot_type), origin.param_display, line)
	case .Annotation:
		return fmt.aprintf("%s is declared %s at line %d", slot_label, w_type_name(slot_type), line)
	case .Return:
		return fmt.aprintf("%s is declared to return %s (line %d)", slot_label, w_type_name(slot_type), line)
	case .None:
	}
	return fmt.aprintf("%s is %s", slot_label, w_type_name(slot_type))
}

w_sort_diags :: proc() {
	for i in 1 ..< len(w_diags) {
		j := i
		for j > 0 && w_diags[j].pos < w_diags[j - 1].pos {
			tmp := w_diags[j]
			w_diags[j] = w_diags[j - 1]
			w_diags[j - 1] = tmp
			j -= 1
		}
	}
}

w_print_diag :: proc(d: W_Diag, as_error: bool) {
	progress_clear()
	line, col := line_col(d.pos)
	severity := "error" if as_error else "warning"
	msg := demangle_text(d.message)
	fmt.eprintf("%s:%d:%d: %s: %s\n", path_at(d.pos), line, col + 1, severity, msg)
	base_start := 0
	base_end := len(source)
	if source_is_combined && len(source_units) > 0 {
		u := source_units[unit_of_pos(d.pos)]
		base_start = int(u.base)
		base_end = int(u.base + u.length)
	}
	line_start := int(d.pos)
	if line_start > base_end {
		line_start = base_end
	}
	for line_start > base_start && source[line_start - 1] != '\n' {
		line_start -= 1
	}
	line_end := line_start
	for line_end < base_end && source[line_end] != '\n' && source[line_end] != '\r' {
		line_end += 1
	}
	fmt.eprintfln("%s", string(source[line_start:line_end]))
	caret_end := int(d.pos)
	if caret_end > line_end {
		caret_end = line_end
	}
	if caret_end < line_start {
		caret_end = line_start
	}
	for r in string(source[line_start:caret_end]) {
		if r == '\t' {
			fmt.eprintf("\t")
		} else {
			fmt.eprintf(" ")
		}
	}
	fmt.eprintln("^")
}

// ---------------------------------------------------------------------------
// Scopes and declarations
// ---------------------------------------------------------------------------

w_new_scope :: proc(owner: u32 = 0) -> ^W_Scope {
	s := new(W_Scope)
	s.vars = make(map[u32]^W_Var, 16)
	s.owner = owner
	return s
}

w_new_var :: proc(name: u32, label, decl_label: string, is_param: bool) -> ^W_Var {
	v := new(W_Var)
	v.name = name
	v.label = label
	v.decl_label = decl_label
	v.wtype = wn_unknown
	v.is_param = is_param
	v.seen = make([dynamic]^WType, 0, 2, context.allocator)
	return v
}

w_scope_get_create :: proc(scope: ^W_Scope, name: u32, label, decl_label: string, is_param: bool) -> ^W_Var {
	if v, ok := scope.vars[name]; ok {
		return v
	}
	v := w_new_var(name, label, decl_label, is_param)
	v.owner = scope.owner
	k := w_scope_key(scope.owner, name)
	if w_var_widened[k] {
		v.widened = true
	}
	if w_var_tainted[k] {
		v.tainted = true
	}
	scope.vars[name] = v
	return v
}

w_lookup_var_opt :: proc(name: u32) -> (^W_Var, bool) {
	for i := len(w_scopes) - 1; i >= 0; i -= 1 {
		scope := w_scopes[i]
		if v, ok := scope.vars[name]; ok {
			return v, true
		}
	}
	return nil, false
}

w_var_read_type :: proc(v: ^W_Var) -> ^WType {
	if v == nil {
		return wn_unknown
	}
	if v.widened {
		return w_loose_alias(v.container_alias)
	}
	if v.tainted {
		return wn_loose
	}
	if v.declared {
		return v.wtype
	}
	if v.is_param {
		return wn_unknown
	}
	if len(v.seen) == 1 {
		return v.wtype
	}
	return wn_unknown
}

w_same_kind :: proc(a, b: ^WType) -> bool {
	if a == nil || b == nil {
		return false
	}
	if a.kind != b.kind {
		return false
	}
	if a.kind == .Instance || a.kind == .Class_Obj {
		return a.cls == b.cls
	}
	return true
}

w_risky :: proc(t: ^WType) -> bool {
	return t == nil || t.kind == .Unknown || t.kind == .Union
}

w_note_untyped_var :: proc(v: ^W_Var, vt: ^WType, pos: u32) {
	if vt == nil {
		return
	}
	if w_is_loose_value(vt) {
		if !v.tainted {
			v.tainted = true
			k := w_scope_key(v.owner, v.name)
			if !w_var_tainted[k] {
				w_var_tainted[k] = true
				w_analysis_changed = true
			}
		}
		return
	}
	if vt.kind == .Unknown || vt.kind == .Union || v.is_param {
		return
	}
	if len(v.seen) == 0 {
		append(&v.seen, vt)
		v.wtype = vt
		return
	}
	for r in v.seen {
		if w_same_kind(r, vt) {
			if w_is_container_kind(r.kind) && w_is_container_kind(vt.kind) {
				w_alias_union(v.wtype, vt)
			}
			return
		}
	}
	prev := v.seen[0]
	append(&v.seen, vt)
	v.wtype = wn_unknown
	if w_warn_options.mixed && !v.mixed_warned {
		v.mixed_warned = true
		w_add_diag(pos, .Mixed, "%s holds %s and %s, so it is stored as a tagged value and access is slower [-Wmixed]", v.label, w_type_name(prev), w_type_name(vt))
	}
}

w_note_untyped_field :: proc(fld: ^W_Field, vt: ^WType, pos: u32) {
	if vt == nil {
		return
	}
	if w_is_loose_value(vt) {
		if !fld.tainted {
			fld.tainted = true
			k := w_field_key(fld.cid, fld.name)
			if !w_field_tainted[k] {
				w_field_tainted[k] = true
				w_analysis_changed = true
			}
		}
		return
	}
	if vt.kind == .Unknown || vt.kind == .Union {
		return
	}
	if len(fld.seen) == 0 {
		append(&fld.seen, vt)
		fld.wtype = vt
		return
	}
	for r in fld.seen {
		if w_same_kind(r, vt) {
			if w_is_container_kind(r.kind) && w_is_container_kind(vt.kind) {
				w_alias_union(fld.wtype, vt)
			}
			return
		}
	}
	prev := fld.seen[0]
	append(&fld.seen, vt)
	fld.wtype = wn_unknown
	if w_warn_options.mixed && !fld.mixed_warned {
		fld.mixed_warned = true
		w_add_diag(pos, .Mixed, "field %s holds %s and %s, so it is stored as a tagged value and access is slower [-Wmixed]", fld.label, w_type_name(prev), w_type_name(vt))
	}
}

w_get_or_create_field :: proc(cid: int, name: u32) -> ^W_Field {
	key := w_field_key(cid, name)
	if f, ok := w_fields[key]; ok {
		return f
	}
	f := new(W_Field)
	f.cid = cid
	f.name = name
	if cid >= 0 && cid < len(classes) {
		f.label = fmt.aprintf("%s.%s", intern_get(classes[cid].display_name), intern_get(name))
	} else {
		f.label = intern_get(name)
	}
	f.wtype = wn_unknown
	f.seen = make([dynamic]^WType, 0, 2, context.allocator)
	if w_field_widened[key] {
		f.widened = true
	}
	if w_field_tainted[key] {
		f.tainted = true
	}
	w_fields[key] = f
	return f
}

w_find_field :: proc(cid: int, name: u32) -> ^W_Field {
	if f, ok := w_fields[w_field_key(cid, name)]; ok {
		return f
	}
	return nil
}

w_field_read_type :: proc(cid: int, name: u32) -> ^WType {
	f := w_find_field(cid, name)
	if f != nil {
		if f.widened {
			return w_loose_alias(f.container_alias)
		}
		if f.tainted {
			return wn_loose
		}
		if f.declared || len(f.seen) == 1 {
			return f.wtype
		}
	}
	return wn_unknown
}

// ---------------------------------------------------------------------------
// Pass setup: classes, function signatures, fields
// ---------------------------------------------------------------------------

w_build_func :: proc(node: u32, cid: int, label: string) -> ^W_Func {
	params := list_get(nodes[node].b)
	count := len(params) / 3
	ps := make([]W_Param, count, context.allocator)
	for i in 0 ..< count {
		pname := params[3 * i]
		word := params[3 * i + 1]
		annotation, _ := param_split(word)
		has_default := word != 0 && nodes[word].kind == .Param_Default
		ann: ^WType = nil
		ann_pos := nodes[node].pos
		if annotation != 0 && !param_special(word) {
			ann = w_annotation(annotation)
			ann_pos = nodes[annotation].pos
			if i != 0 || cid < 0 {
				plabel := fmt.aprintf("parameter '%s' of %s", intern_get(pname), label)
				w_set_shape_meta(ann, plabel, ann_pos, "", false)
			}
		}
		if i == 0 && cid >= 0 {
			ann = nil // the receiver is always the class instance
		}
		ps[i] = W_Param{name = pname, ann = ann, ann_pos = ann_pos, has_default = has_default}
	}
	f := new(W_Func)
	f.node = node
	f.name = nodes[node].a
	f.label = label
	f.is_method = cid >= 0
	f.class_id = cid
	f.params = ps
	if nodes[node].d != 0 {
		f.ret = w_annotation(nodes[node].d)
		f.ret_ann = true
		f.ret_pos = nodes[nodes[node].d].pos
		w_set_shape_meta(f.ret, label, f.ret_pos, "", false)
	}
	return f
}

w_build_classes_and_funcs :: proc() {
	for i in 0 ..< len(classes) {
		w_class_ids[classes[i].name] = i
	}
	for stmt in list_get(nodes[module_root].a) {
		nd := nodes[stmt]
		if nd.kind == .Func_Def {
			name := nd.a
			label := intern_get(name)
			f := w_build_func(stmt, -1, label)
			w_func_of_node[stmt] = f
			if _, exists := w_funcs[name]; exists {
				w_func_dup[name] = true
			} else {
				w_funcs[name] = f
			}
			append(&w_module_nodes, stmt)
		} else if nd.kind == .Class_Def {
			cid, ok := w_class_ids[nd.a]
			if !ok {
				continue
			}
			for member in list_get(nd.b) {
				mn := nodes[member]
				if mn.kind == .Func_Def {
					mname := mn.a
					label := fmt.aprintf("%s.%s", intern_get(classes[cid].display_name), intern_get(mname))
					mf := w_build_func(member, cid, label)
					w_methods[w_field_key(cid, mname)] = mf
					w_method_of_node[member] = mf
					append(&w_method_nodes, W_Method_Node{node = member, cid = cid})
				}
			}
		} else if nd.kind == .Import {
			words := list_get(nd.a)
			if len(words) == 2 && intern_get(words[0]) == "math" {
				bound := words[1] if words[1] != 0 else words[0]
				w_math_aliases[bound] = true
			}
		} else if nd.kind == .Import_From {
			if nd.b == 0 && intern_get(nd.a) == "math" {
				if nd.d == 1 {
					for nm in ld_public_names() {
						id := intern(nm)
						if _, is_const := math_const_from_name(id); is_const {
							w_math_consts[id] = true
						} else if fn, is_fn := math_fn_from_name(id); is_fn {
							w_math_fns[id] = fn
						}
					}
				} else {
					names := list_get(nd.c)
					for i := 0; i + 1 < len(names); i += 2 {
						bound := names[i + 1] if names[i + 1] != 0 else names[i]
						if _, is_const := math_const_from_name(names[i]); is_const {
							w_math_consts[bound] = true
						} else if fn, is_fn := math_fn_from_name(names[i]); is_fn {
							w_math_fns[bound] = fn
						}
					}
				}
			}
		}
	}
}

w_is_math_alias :: proc(n: u32) -> bool {
	if n == 0 || nodes[n].kind != .Name {
		return false
	}
	name := nodes[n].a
	if _, is_var := w_lookup_var_opt(name); is_var {
		return false
	}
	return w_math_aliases[name]
}

w_math_fn_wtype :: proc(fn: Math_Fn) -> ^WType {
	switch math_call_result_type(fn) {
	case TY_FLOAT:
		return wn_float
	case TY_INT:
		return wn_int
	case TY_BOOL:
		return wn_bool
	case TY_TUPLE:
		if fn == .Modf {
			items := make([]^WType, 2, context.allocator)
			items[0] = wn_float
			items[1] = wn_float
			return w_tuple_type(items, false)
		}
		if fn == .Frexp {
			items := make([]^WType, 2, context.allocator)
			items[0] = wn_float
			items[1] = wn_int
			return w_tuple_type(items, false)
		}
	}
	return wn_unknown
}

w_maybe_infer_field_assign :: proc(cid: int, initf: ^W_Func, target: u32, rhs_node: u32, recv_name: u32, idxmap: map[u32]int) {
	tn := nodes[target]
	if tn.kind != .Attribute {
		return
	}
	obj := nodes[tn.a]
	if obj.kind != .Name || obj.a != recv_name {
		return
	}
	rhs := nodes[rhs_node]
	if rhs.kind != .Name {
		return
	}
	pi, ok := idxmap[rhs.a]
	if !ok {
		return
	}
	p := initf.params[pi]
	if p.ann == nil {
		return
	}
	fld := w_get_or_create_field(cid, tn.b)
	if fld.declared {
		return
	}
	fld.declared = true
	fld.wtype = p.ann
	fld.origin = W_Origin{
		kind = .Param,
		pos = p.ann_pos,
		param_display = fmt.aprintf("%s: %s", intern_get(p.name), w_type_name(p.ann)),
	}
	if fld.wtype != nil && w_is_container_kind(fld.wtype.kind) {
		w_set_shape_meta(fld.wtype, fld.label, p.ann_pos, fmt.aprintf("%s: %s", intern_get(p.name), w_type_name(p.ann)), true, true)
	}
}

w_scan_init_fields :: proc(cid: int, initf: ^W_Func, ref: u32, recv_name: u32, idxmap: map[u32]int) {
	for stmt in list_get(ref) {
		nd := nodes[stmt]
		#partial switch nd.kind {
		case .Assign:
			w_maybe_infer_field_assign(cid, initf, nd.a, nd.b, recv_name, idxmap)
			for extra in list_get(nd.c) {
				w_maybe_infer_field_assign(cid, initf, extra, nd.b, recv_name, idxmap)
			}
		case .If:
			w_scan_init_fields(cid, initf, nd.b, recv_name, idxmap)
			w_scan_init_fields(cid, initf, nd.c, recv_name, idxmap)
		case .While:
			w_scan_init_fields(cid, initf, nd.b, recv_name, idxmap)
		case .For:
			w_scan_init_fields(cid, initf, nd.c, recv_name, idxmap)
		case .Try:
			for blk in ck_try_blocks(nd) {
				w_scan_init_fields(cid, initf, blk, recv_name, idxmap)
			}
		}
	}
}

w_build_fields :: proc() {
	// class-level field annotations first
	for cid in 0 ..< len(classes) {
		cnode := classes[cid].node
		for member in list_get(nodes[cnode].b) {
			mn := nodes[member]
			if mn.kind == .Ann_Assign && mn.c == 0 {
				tn := nodes[mn.a]
				if tn.kind == .Name {
					fld := w_get_or_create_field(cid, tn.a)
					if !fld.declared {
						fld.declared = true
						fld.wtype = w_annotation(mn.b)
						fld.origin = W_Origin{kind = .Annotation, pos = mn.pos}
						w_set_shape_meta(fld.wtype, fld.label, mn.pos, "", false)
					}
				}
			}
		}
	}
	// fields mypy infers from self.f = <annotated parameter> in __init__
	for cid in 0 ..< len(classes) {
		initf, ok := w_methods[w_field_key(cid, w_init_id)]
		if !ok {
			continue
		}
		params := list_get(nodes[initf.node].b)
		if len(params) < 3 {
			continue
		}
		recv_name := params[0]
		idxmap := make(map[u32]int, 8)
		for i in 1 ..< len(initf.params) {
			if initf.params[i].ann != nil {
				idxmap[initf.params[i].name] = i
			}
		}
		if len(idxmap) > 0 {
			w_scan_init_fields(cid, initf, nodes[initf.node].c, recv_name, idxmap)
		}
	}
}

// ---------------------------------------------------------------------------
// Annotation resolution and expression types
// ---------------------------------------------------------------------------

w_lookup_var_type :: proc(name: u32) -> ^WType {
	if v, ok := w_lookup_var_opt(name); ok {
		return w_var_read_type(v)
	}
	if cid, ok := w_class_ids[name]; ok {
		return w_class_obj_type(cid)
	}
	if name == u32(Name_Id.Dunder_Name) {
		return wn_str
	}
	if w_math_consts[name] {
		return wn_float
	}
	return wn_unknown
}

w_iter_elem :: proc(it: ^WType) -> ^WType {
	if it == nil {
		return wn_unknown
	}
	if it.loose {
		return wn_loose
	}
	if w_shape_loose(it) {
		return wn_loose
	}
	#partial switch it.kind {
	case .List, .Set:
		return w_eff_elem(it)
	case .Dict:
		return w_eff_key(it)
	case .Str:
		return wn_str
	case .Tuple:
		if it.variadic {
			return w_eff_elem(it)
		}
		if len(it.items) == 0 {
			return wn_unknown
		}
		return w_join_known(it.items)
	}
	return wn_unknown
}

// Element type of the iterable node of a for loop or comprehension (range produces ints).
w_iter_elem_node :: proc(node: u32) -> ^WType {
	if node != 0 {
		nd := nodes[node]
		if nd.kind == .Call && nodes[nd.a].kind == .Name && intern_get(nodes[nd.a].a) == "range" {
			return wn_int
		}
	}
	return w_iter_elem(w_expr(node))
}

w_num_bin :: proc(a, b: ^WType, div: bool) -> ^WType {
	if a == nil || b == nil || a.kind == .Unknown || b.kind == .Unknown {
		return wn_unknown
	}
	if div {
		if w_is_numeric(a) && w_is_numeric(b) {
			return wn_float
		}
		return wn_unknown
	}
	if !w_is_numeric(a) || !w_is_numeric(b) {
		return wn_unknown
	}
	if a.kind == .Float || b.kind == .Float {
		return wn_float
	}
	return wn_int
}

w_binary_type :: proc(op: Op, a, b: ^WType) -> ^WType {
	if a == nil || b == nil {
		return wn_unknown
	}
	if a.kind == .Unknown || b.kind == .Unknown {
		if (a.kind == .Unknown && a.loose) || (b.kind == .Unknown && b.loose) {
			return wn_loose
		}
		return wn_unknown
	}
	#partial switch op {
	case .Add:
		if a.kind == .Str && b.kind == .Str {
			return wn_str
		}
		if a.kind == .List && b.kind == .List {
			return w_list_type(w_join_known([]^WType{a.elem, b.elem}))
		}
		return w_num_bin(a, b, false)
	case .Sub, .Floor_Div, .Pow:
		return w_num_bin(a, b, false)
	case .Mul:
		if a.kind == .Str && (b.kind == .Int || b.kind == .Bool) {
			return wn_str
		}
		if b.kind == .Str && (a.kind == .Int || a.kind == .Bool) {
			return wn_str
		}
		if a.kind == .List && (b.kind == .Int || b.kind == .Bool) {
			return a
		}
		if b.kind == .List && (a.kind == .Int || a.kind == .Bool) {
			return b
		}
		return w_num_bin(a, b, false)
	case .Div:
		return w_num_bin(a, b, true)
	case .Mod:
		if a.kind == .Str {
			return wn_str
		}
		return w_num_bin(a, b, false)
	case .Shl, .Shr:
		return wn_int
	case .Bit_And, .Bit_Or, .Bit_Xor:
		if a.kind == .Bool && b.kind == .Bool {
			return wn_bool
		}
		if w_is_numeric(a) && w_is_numeric(b) {
			return wn_int
		}
		return wn_unknown
	}
	return wn_unknown
}

w_eval_all_args :: proc(nd: Node) {
	for arg in list_get(nd.b) {
		_ = w_expr(arg)
	}
	kws := list_get(nd.c)
	for i := 0; i + 1 < len(kws); i += 2 {
		_ = w_expr(kws[i + 1])
	}
}

// Can the expression's runtime value be an arbitrary Python object (not just a type our model lacks)?
w_node_arbitrary :: proc(n: u32) -> bool {
	if n == 0 {
		return true
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit:
		return false
	case .Name:
		if v, ok := w_lookup_var_opt(nd.a); ok {
			if v.widened || v.tainted {
				return true
			}
			if v.declared {
				return v.wtype.kind == .Union || v.wtype.kind == .Unknown
			}
			if v.is_param || len(v.seen) == 0 {
				return true
			}
			return v.wtype.kind == .Unknown || v.wtype.kind == .Union
		}
		if _, ok := w_funcs[nd.a]; ok {
			return false
		}
		if _, ok := w_class_ids[nd.a]; ok {
			return false
		}
		if w_math_consts[nd.a] {
			return false
		}
		return true
	case .Call:
		cn := nodes[nd.a]
		if cn.kind == .Attribute {
			if w_is_math_alias(cn.a) {
				if fn, ok := math_fn_from_name(cn.b); ok {
					return math_call_result_type(fn) == TY_VALUE
				}
				return true
			}
			recv := w_expr(cn.a)
			if recv != nil && recv.kind == .Instance {
				if mf, ok := w_methods[w_field_key(int(recv.cls), cn.b)]; ok {
					return !mf.ret_ann
				}
			}
			if recv != nil && (w_is_container_kind(recv.kind) || recv.kind == .Str || recv.kind == .Tuple) {
				return false
			}
			return true
		}
		if cn.kind == .Name {
			name_text := intern_get(cn.a)
			if f, ok := w_funcs[cn.a]; ok {
				return !f.ret_ann
			}
			if _, ok := w_class_ids[cn.a]; ok {
				return false
			}
			if _, is_var := w_lookup_var_opt(cn.a); is_var {
				return true
			}
			if fn, ok := w_math_fns[cn.a]; ok {
				return math_call_result_type(fn) == TY_VALUE
			}
			switch name_text {
			case "type", "str", "repr", "len", "abs", "min", "max", "int", "float", "bool", "list", "tuple",
			     "sum", "ord", "chr", "format", "sorted", "set", "frozenset", "range", "enumerate", "zip", "reversed",
			     "any", "all":
				return false
			}
			if name_text == "__canopy_unpack" {
				return true
			}
			return false
		}
		return true
	case .Attribute:
		if w_is_math_alias(nd.a) {
			_, is_const := math_const_from_name(nd.b)
			return !is_const
		}
		obj := w_expr(nd.a)
		if obj != nil && obj.kind == .Instance {
			f := w_find_field(int(obj.cls), nd.b)
			if f != nil {
				if f.widened || f.tainted {
					return true
				}
				if f.declared || len(f.seen) == 1 {
					return false
				}
			}
			return true
		}
		if obj != nil && obj.kind == .Class_Obj {
			f := w_find_field(int(obj.cls), nd.b)
			if f != nil && f.declared {
				return false
			}
		}
		return true
	case .Subscript:
		obj := w_expr(nd.a)
		if obj == nil {
			return true
		}
		if w_is_container_kind(obj.kind) {
			if w_shape_loose(obj) {
				return true
			}
			el: ^WType = nil
			#partial switch obj.kind {
			case .List, .Set, .Tuple:
				el = obj.elem
			case .Dict:
				el = obj.val
			}
			if el == nil || el.kind == .Unknown || el.kind == .Union {
				return true
			}
			return false
		}
		if obj.kind == .Str {
			return false
		}
		return true
	case .If_Exp:
		return w_node_arbitrary(nd.b) || w_node_arbitrary(nd.c)
	case .Bool_Op:
		return w_node_arbitrary(nd.a) || w_node_arbitrary(nd.b)
	case .Unary:
		return w_node_arbitrary(nd.a)
	case .Binary:
		return w_node_arbitrary(nd.a) || w_node_arbitrary(nd.b)
	case .Compare:
		return false
	case .List_Display, .Tuple_Display, .Dict_Display, .Set_Display:
		return false
	}
	return true
}

w_check_one_param :: proc(fn: ^W_Func, pi: int, arg: u32, vt: ^WType) -> bool {
	p := fn.params[pi]
	if p.ann == nil {
		shape := w_value_alias_shape(vt)
		if shape != nil {
			w_mark_loose(shape)
		}
		return false
	}
	if w_compatible(p.ann, vt, false) {
		if w_is_loose_value(vt) {
			shape := w_value_alias_shape(vt)
			if shape != nil {
				w_mark_loose(shape)
			}
			if w_is_container_kind(p.ann.kind) {
				w_mark_loose(p.ann)
			}
			w_note_plan(&w_plan_arg_width, nodes[arg].pos)
			if fn.is_method {
				pos := nodes[fn.node].pos
				if !w_func_return_value[pos] {
					w_func_return_value[pos] = true
					w_analysis_changed = true
				}
			}
			return true
		}
		if w_is_container_kind(p.ann.kind) && vt != nil && w_is_container_kind(vt.kind) {
			w_alias_union(p.ann, vt)
		} else if w_is_container_kind(p.ann.kind) && (vt == nil || vt.kind == .Unknown) {
			w_mark_loose(p.ann)
		}
		if w_risky(vt) {
			w_note_plan(&w_plan_arg_width, nodes[arg].pos)
			if w_is_container_kind(p.ann.kind) {
				w_mark_loose(p.ann)
			}
			if fn.is_method {
				pos := nodes[fn.node].pos
				if !w_func_return_value[pos] {
					w_func_return_value[pos] = true
					w_analysis_changed = true
				}
			}
			return w_node_arbitrary(arg)
		}
		return false
	}
	w_note_plan(&w_plan_arg_width, nodes[arg].pos)
	w_add_diag(nodes[arg].pos, .Annotation, "parameter '%s' of %s is %s (line %d), but %s is passed here [-Wannotation]", intern_get(p.name), fn.label, w_type_name(p.ann), w_line_of(p.ann_pos), w_type_name(vt))
	if w_is_container_kind(p.ann.kind) {
		w_mark_loose(p.ann)
	}
	shape := w_value_alias_shape(vt)
	if shape != nil {
		w_mark_loose(shape)
	}
	if fn.is_method {
		pos := nodes[fn.node].pos
		if !w_func_return_value[pos] {
			w_func_return_value[pos] = true
			w_analysis_changed = true
		}
	}
	return true
}

w_check_call_args :: proc(fn: ^W_Func, nd: Node, skip: int) -> bool {
	tainted := false
	pos_args := list_get(nd.b)
	for arg, i in pos_args {
		vt := w_expr(arg)
		pi := skip + i
		if pi < len(fn.params) {
			if w_check_one_param(fn, pi, arg, vt) {
				tainted = true
			}
		}
	}
	kws := list_get(nd.c)
	for i := 0; i + 1 < len(kws); i += 2 {
		kw := kws[i]
		arg := kws[i + 1]
		vt := w_expr(arg)
		found := -1
		for pi in skip ..< len(fn.params) {
			if fn.params[pi].name == kw {
				found = pi
				break
			}
		}
		if found >= 0 {
			if w_check_one_param(fn, found, arg, vt) {
				tainted = true
			}
		}
	}
	return tainted
}

w_builtin_call :: proc(name_text: string, nd: Node) -> ^WType {
	w_eval_all_args(nd)
	args := list_get(nd.b)
	first: ^WType = wn_unknown
	if len(args) > 0 {
		first = w_expr(args[0])
	}
	switch name_text {
	case "print":
		return wn_none
	case "len":
		return wn_int
	case "str", "repr", "format", "<format>":
		return wn_str
	case "int":
		return wn_int
	case "float":
		return wn_float
	case "bool":
		return wn_bool
	case "ord":
		return wn_int
	case "chr":
		return wn_str
	case "type":
		return wn_type_obj
	case "isinstance", "hasattr":
		return wn_bool
	case "setattr", "delattr":
		return wn_none
	case "abs":
		if first != nil && first.loose {
			return wn_loose
		}
		if first != nil && first.kind == .Bool {
			return wn_int
		}
		if first != nil && (first.kind == .Int || first.kind == .Float) {
			return first
		}
		return wn_unknown
	case "min", "max":
		if len(args) == 1 {
			return w_iter_elem(first)
		}
		types := make([dynamic]^WType, 0, len(args), context.temp_allocator)
		for arg in args {
			append(&types, w_expr(arg))
		}
		return w_join_known(types[:])
	case "list":
		if first != nil && first.kind == .List {
			return first
		}
		el := w_iter_elem(first)
		return w_list_type(el)
	case "tuple":
		return wn_unknown
	case "dict":
		return w_dict_type(wn_unknown, wn_unknown)
	case "set", "frozenset":
		return w_set_type(w_iter_elem(first))
	case "sorted":
		return w_list_type(w_iter_elem(first))
	case "sum":
		el := w_iter_elem(first)
		if el != nil && el.loose {
			return wn_loose
		}
		if el != nil && el.kind == .Bool {
			return wn_int
		}
		if el != nil && (el.kind == .Int || el.kind == .Float) {
			return el
		}
		return wn_unknown
	case "any", "all":
		return wn_bool
	case "range", "enumerate", "zip", "reversed", "globals", "getattr":
		return wn_unknown
	}
	return wn_unknown
}

w_builtin_method_result :: proc(recv: ^WType, name: u32) -> ^WType {
	if recv == nil {
		return wn_unknown
	}
	text := intern_get(name)
	#partial switch recv.kind {
	case .List:
		switch text {
		case "append", "extend", "sort", "reverse", "clear", "remove", "insert":
			return wn_none
		case "copy":
			if w_shape_loose(recv) {
				return w_list_type(wn_loose)
			}
			return recv
		case "count", "index":
			return wn_int
		case "pop":
			return w_eff_elem(recv)
		}
	case .Str:
		switch text {
		case "upper", "lower", "strip", "lstrip", "rstrip", "replace", "join", "format", "capitalize",
		     "title", "casefold", "center", "ljust", "rjust", "zfill", "expandtabs", "removeprefix", "removesuffix":
			return wn_str
		case "isdigit", "isalpha", "startswith", "endswith", "isupper", "islower", "isspace", "isalnum",
		     "isascii", "isdecimal", "isidentifier", "isnumeric", "isprintable", "istitle":
			return wn_bool
		case "find", "rfind", "index", "rindex", "count":
			return wn_int
		}
	case .Dict:
		switch text {
		case "clear", "update":
			return wn_none
		case "copy":
			if w_shape_loose(recv) {
				return w_dict_type(wn_loose, wn_loose)
			}
			return recv
		case "get", "pop", "setdefault", "keys", "values", "items":
			if w_shape_loose(recv) {
				return wn_loose
			}
			return wn_unknown
		}
	case .Set:
		switch text {
		case "add", "discard", "remove", "clear", "update":
			return wn_none
		case "copy":
			return recv
		}
	case .Int, .Bool, .Float:
		switch text {
		case "bit_length", "bit_count", "numerator", "denominator":
			return wn_int
		case "is_integer":
			return wn_bool
		case "real", "imag", "conjugate":
			return recv
		}
	case .Tuple:
		switch text {
		case "count", "index":
			return wn_int
		}
	}
	return wn_unknown
}

w_expr :: proc(n: u32) -> ^WType {
	if n == 0 {
		return wn_unknown
	}
	if int(n) < len(w_cache) {
		if cached := w_cache[n]; cached != nil {
			return cached
		}
	}
	res := w_expr_uncached(n)
	if int(n) < len(w_cache) {
		w_cache[n] = res
	}
	return res
}

w_expr_uncached :: proc(n: u32) -> ^WType {
	nd := nodes[n]
	#partial switch nd.kind {
	case .Int_Lit:
		return wn_int
	case .Float_Lit:
		return wn_unknown if .Imag_Lit in nd.flags else wn_float
	case .Str_Lit:
		return wn_str
	case .Bool_Lit:
		return wn_bool
	case .None_Lit:
		return wn_none
	case .Ellipsis_Lit:
		return wn_unknown
	case .Name:
		return w_lookup_var_type(nd.a)
	case .Unary:
		vt := w_expr(nd.a)
		if nd.op == .Not {
			return wn_bool
		}
		if nd.op == .Invert {
			if vt != nil && (vt.kind == .Bool || vt.kind == .Int) {
				return wn_int
			}
			return wn_unknown
		}
		if vt != nil && vt.kind == .Bool {
			return wn_int
		}
		if vt != nil && (vt.kind == .Int || vt.kind == .Float) {
			return vt
		}
		return wn_unknown
	case .Binary:
		a := w_expr(nd.a)
		b := w_expr(nd.b)
		return w_binary_type(nd.op, a, b)
	case .Bool_Op:
		a := w_expr(nd.a)
		b := w_expr(nd.b)
		if a != nil && b != nil && !w_type_equal(a, b) {
			return w_union2(a, b)
		}
		return a
	case .Compare:
		_ = w_expr(nd.a)
		pairs := list_get(nd.b)
		for i := 0; i + 1 < len(pairs); i += 2 {
			_ = w_expr(pairs[i + 1])
		}
		return wn_bool
	case .If_Exp:
		_ = w_expr(nd.a)
		a := w_expr(nd.b)
		b := w_expr(nd.c)
		if a != nil && b != nil && !w_type_equal(a, b) {
			return w_union2(a, b)
		}
		return a
	case .Call:
		return w_check_call(n)
	case .List_Display:
		items := list_get(nd.a)
		types := make([dynamic]^WType, 0, len(items), context.temp_allocator)
		for it in items {
			append(&types, w_expr(it))
		}
		res := w_list_type(w_join_known(types[:]))
		if res.elem != nil && w_is_container_kind(res.elem.kind) {
			for t in types {
				if t != nil && w_is_container_kind(t.kind) {
					w_alias_union(res.elem, t)
				}
			}
		}
		return res
	case .Tuple_Display:
		items := list_get(nd.a)
		arr := make([]^WType, len(items), context.allocator)
		for it, i in items {
			arr[i] = w_expr(it)
		}
		return w_tuple_type(arr, false)
	case .Dict_Display:
		words := list_get(nd.a)
		keys := make([dynamic]^WType, 0, len(words) / 2, context.temp_allocator)
		vals := make([dynamic]^WType, 0, len(words) / 2, context.temp_allocator)
		for i := 0; i + 1 < len(words); i += 2 {
			if is_dict_unpack_key(words[i]) {
				// `**m`: the entries of a known dict type, else nothing is known about them
				mt := w_expr(words[i + 1])
				if mt != nil && mt.kind == .Dict {
					append(&keys, mt.key)
					append(&vals, mt.val)
				} else {
					append(&keys, wn_unknown)
					append(&vals, wn_unknown)
				}
				continue
			}
			append(&keys, w_expr(words[i]))
			append(&vals, w_expr(words[i + 1]))
		}
		key_t := w_join_known(keys[:])
		val_t := w_join_known(vals[:])
		res := w_dict_type(key_t, val_t)
		if key_t != nil && w_is_container_kind(key_t.kind) {
			for t in keys {
				if t != nil && w_is_container_kind(t.kind) {
					w_alias_union(key_t, t)
				}
			}
		}
		if val_t != nil && w_is_container_kind(val_t.kind) {
			for t in vals {
				if t != nil && w_is_container_kind(t.kind) {
					w_alias_union(val_t, t)
				}
			}
		}
		return res
	case .Set_Display:
		items := list_get(nd.a)
		types := make([dynamic]^WType, 0, len(items), context.temp_allocator)
		for it in items {
			append(&types, w_expr(it))
		}
		res := w_set_type(w_join_known(types[:]))
		if res.elem != nil && w_is_container_kind(res.elem.kind) {
			for t in types {
				if t != nil && w_is_container_kind(t.kind) {
					w_alias_union(res.elem, t)
				}
			}
		}
		return res
	case .Subscript:
		obj := w_expr(nd.a)
		idx := nd.b
		if obj != nil && obj.kind == .Unknown && obj.loose {
			if idx != 0 {
				_ = w_expr(idx)
			}
			return wn_loose
		}
		if idx != 0 && nodes[idx].kind == .Slice {
			_ = w_expr(idx)
			if obj != nil {
				#partial switch obj.kind {
				case .Str:
					return wn_str
				case .List:
					if w_shape_loose(obj) {
						return w_list_type(wn_loose)
					}
					return obj
				case .Tuple:
					return obj
				}
			}
			return wn_unknown
		}
		_ = w_expr(idx)
		if obj == nil {
			return wn_unknown
		}
		#partial switch obj.kind {
		case .Str:
			return wn_str
		case .List:
			return w_eff_elem(obj)
		case .Dict:
			return w_eff_val(obj)
		case .Tuple:
			if w_shape_loose(obj) {
				return wn_loose
			}
			if obj.variadic {
				return w_eff_elem(obj)
			}
			if idx != 0 && nodes[idx].kind == .Int_Lit {
				v := node_i64(nodes[idx])
				ln := i64(len(obj.items))
				if ln > 0 {
					if v < 0 {
						v += ln
					}
					if v >= 0 && v < ln {
						return obj.items[v]
					}
				}
			}
			if len(obj.items) > 0 {
				return w_join_known(obj.items)
			}
			return wn_unknown
		}
		return wn_unknown
	case .Attribute:
		if w_is_math_alias(nd.a) {
			if _, ok := math_const_from_name(nd.b); ok {
				return wn_float
			}
			return wn_unknown
		}
		obj := w_expr(nd.a)
		if obj == nil {
			return wn_unknown
		}
		#partial switch obj.kind {
		case .Instance:
			return w_field_read_type(int(obj.cls), nd.b)
		case .Class_Obj:
			if nd.b == u32(Name_Id.Dunder_Name) {
				return wn_str
			}
			return w_field_read_type(int(obj.cls), nd.b)
		case .Type_Obj:
			if nd.b == u32(Name_Id.Dunder_Name) {
				return wn_str
			}
			return wn_unknown
		}
		return wn_unknown
	case .Slice:
		if nd.a != 0 {
			_ = w_expr(nd.a)
		}
		if nd.b != 0 {
			_ = w_expr(nd.b)
		}
		if nd.c != 0 {
			_ = w_expr(nd.c)
		}
		return wn_unknown
	case .List_Comp, .Gen_Exp:
		return w_expr_comp(n)
	case .Lambda:
		return w_expr_lambda(n)
	case .Starred:
		if nd.a != 0 {
			_ = w_expr(nd.a)
		}
		return wn_unknown
	case .Walrus:
		vt := w_expr(nd.b)
		w_store_target(nd.a, vt, nodes[nd.b].pos)
		return vt
	case .Param_Default:
		return wn_unknown
	}
	return wn_unknown
}

w_expr_comp :: proc(n: u32) -> ^WType {
	nd := nodes[n]
	clauses := list_get(nd.b)
	scope := w_new_scope(0xffff_ffff)
	pushed := false
	for cf in clauses {
		cfn := nodes[cf]
		elem := w_iter_elem_node(cfn.b)
		if !pushed {
			append(&w_scopes, scope)
			pushed = true
		}
		w_bind_comp_target(cfn.a, elem, scope)
		for cond in list_get(cfn.c) {
			_ = w_expr(cond)
		}
	}
	elem_type := w_expr(nd.a)
	if pushed {
		pop(&w_scopes)
	}
	if nd.kind == .List_Comp {
		if nd.c == 1 {
			return w_set_type(elem_type)
		}
		if nd.c == 2 {
			if elem_type != nil && elem_type.kind == .Tuple && !elem_type.variadic && len(elem_type.items) == 2 {
				return w_dict_type(elem_type.items[0], elem_type.items[1])
			}
			return wn_unknown
		}
	}
	return w_list_type(elem_type)
}

w_bind_comp_target :: proc(target: u32, elem: ^WType, scope: ^W_Scope) {
	if target == 0 {
		return
	}
	tn := nodes[target]
	#partial switch tn.kind {
	case .Name:
		name := tn.a
		if w_hidden(name) {
			return
		}
		v := w_scope_get_create(scope, name, fmt.aprintf("variable '%s'", intern_get(name)), intern_get(name), false)
		v.declared = true
		v.wtype = elem
		v.origin = W_Origin{}
	case .Tuple_Display, .List_Display:
		for e in list_get(tn.a) {
			w_bind_comp_target(e, wn_unknown, scope)
		}
	case .Starred:
		w_bind_comp_target(tn.a, wn_unknown, scope)
	}
}

w_expr_lambda :: proc(n: u32) -> ^WType {
	nd := nodes[n]
	saved := w_cur_state
	w_cur_state = nil
	scope := w_new_scope(0xffff_ffff)
	params := list_get(nd.a)
	for i := 0; i + 2 < len(params); i += 3 {
		pname := params[i]
		label := fmt.aprintf("parameter '%s'", intern_get(pname))
		v := w_scope_get_create(scope, pname, label, label, true)
		v.is_param = true
		v.declared = false
	}
	append(&w_scopes, scope)
	_ = w_expr(nd.b)
	pop(&w_scopes)
	w_cur_state = saved
	return wn_unknown
}

w_check_call :: proc(n: u32) -> ^WType {
	nd := nodes[n]
	callee := nd.a
	cn := nodes[callee]
	if cn.kind == .Attribute {
		if w_is_math_alias(cn.a) {
			w_eval_all_args(nd)
			if fn, ok := math_fn_from_name(cn.b); ok {
				return w_math_fn_wtype(fn)
			}
			return wn_unknown
		}
		recv := w_expr(cn.a)
		name := cn.b
		if recv != nil && recv.kind == .Instance {
			if mf, ok := w_methods[w_field_key(int(recv.cls), name)]; ok {
				tainted := w_check_call_args(mf, nd, 1)
				if w_func_return_value[nodes[mf.node].pos] || w_func_ret_loose[nodes[mf.node].pos] || tainted {
					return wn_loose
				}
				if mf.ret_ann {
					return mf.ret
				}
				return wn_unknown
			}
		}
		w_eval_all_args(nd)
		rshape := w_receiver_shape(recv)
		if rshape != nil {
			w_check_container_method(rshape, intern_get(name), nd)
		} else {
			// A method resolved by name at run time may mutate a container passed to it.
			for arg in list_get(nd.b) {
				shape := w_value_alias_shape(w_expr(arg))
				if shape != nil {
					w_mark_loose(shape)
				}
			}
			kws := list_get(nd.c)
			for i := 1; i < len(kws); i += 2 {
				shape := w_value_alias_shape(w_expr(kws[i]))
				if shape != nil {
					w_mark_loose(shape)
				}
			}
		}
		return w_builtin_method_result(recv, name)
	}
	if cn.kind == .Name {
		name_text := intern_get(cn.a)
		if name_text == "__canopy_unpack" || name_text == "<format>" {
			loose := false
			for arg in list_get(nd.b) {
				t := w_expr(arg)
				if w_is_loose_value(t) || (t != nil && w_is_container_kind(t.kind) && w_shape_loose(t)) {
					loose = true
				}
			}
			kws := list_get(nd.c)
			for i := 1; i < len(kws); i += 2 {
				_ = w_expr(kws[i])
			}
			if name_text == "__canopy_unpack" && loose {
				return wn_loose
			}
			return wn_unknown
		}
		if cid, is_cls := w_class_ids[cn.a]; is_cls {
			if initf, ok := w_methods[w_field_key(cid, w_init_id)]; ok {
				_ = w_check_call_args(initf, nd, 1)
			} else {
				w_eval_all_args(nd)
			}
			if classes[cid].dyn {
				return wn_unknown
			}
			return w_instance_type(cid)
		}
		if _, is_var := w_lookup_var_opt(cn.a); is_var {
			for arg in list_get(nd.b) {
				shape := w_value_alias_shape(w_expr(arg))
				if shape != nil {
					w_mark_loose(shape)
				}
			}
			kws := list_get(nd.c)
			for i := 1; i < len(kws); i += 2 {
				shape := w_value_alias_shape(w_expr(kws[i]))
				if shape != nil {
					w_mark_loose(shape)
				}
			}
			return wn_unknown
		}
		switch name_text {
		case "print", "len", "abs", "min", "max", "int", "float", "str", "bool", "range", "repr", "type",
		     "isinstance", "list", "tuple", "dict", "sum", "ord", "chr", "hasattr", "getattr", "setattr",
		     "delattr", "globals", "format", "enumerate", "zip", "sorted", "reversed", "set", "frozenset",
		     "any", "all":
			return w_builtin_call(name_text, nd)
		}
		if f, ok := w_funcs[cn.a]; ok {
			tainted := false
			if w_func_dup[cn.a] {
				w_eval_all_args(nd)
			} else {
				tainted = w_check_call_args(f, nd, 0)
			}
			if w_func_ret_loose[nodes[f.node].pos] || tainted {
				return wn_loose
			}
			if f.ret_ann {
				return f.ret
			}
			return wn_unknown
		}
		if fn, ok := w_math_fns[cn.a]; ok {
			w_eval_all_args(nd)
			return w_math_fn_wtype(fn)
		}
		w_eval_all_args(nd)
		return wn_unknown
	}
	_ = w_expr(callee)
	for arg in list_get(nd.b) {
		shape := w_value_alias_shape(w_expr(arg))
		if shape != nil {
			w_mark_loose(shape)
		}
	}
	kws := list_get(nd.c)
	for i := 1; i < len(kws); i += 2 {
		shape := w_value_alias_shape(w_expr(kws[i]))
		if shape != nil {
			w_mark_loose(shape)
		}
	}
	return wn_unknown
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

w_collect_annotations :: proc(ref: u32, scope: ^W_Scope) {
	for stmt in list_get(ref) {
		nd := nodes[stmt]
		#partial switch nd.kind {
		case .Ann_Assign:
			tn := nodes[nd.a]
			if tn.kind == .Name && !w_hidden(tn.a) {
				v := w_scope_get_create(scope, tn.a, fmt.aprintf("variable '%s'", intern_get(tn.a)), intern_get(tn.a), false)
				if !v.declared && !v.is_param {
					v.declared = true
					v.wtype = w_annotation(nd.b)
					v.origin = W_Origin{kind = .Annotation, pos = nd.pos}
					w_set_shape_meta(v.wtype, intern_get(tn.a), nd.pos, "", false)
				}
			}
		case .Assign:
			if ann, annotated := ld_dyn_annotation[stmt]; annotated && w_module_scope != nil {
				tn := nodes[nd.a]
				if tn.kind == .Name && !w_hidden(tn.a) {
					v := w_scope_get_create(w_module_scope, tn.a, fmt.aprintf("variable '%s'", intern_get(tn.a)), intern_get(tn.a), false)
					if !v.declared && !v.is_param {
						v.declared = true
						v.wtype = w_annotation(ann)
						v.origin = W_Origin{kind = .Annotation, pos = nd.pos}
						w_set_shape_meta(v.wtype, intern_get(tn.a), nd.pos, "", false)
					}
				}
			}
		case .If:
			w_collect_annotations(nd.b, scope)
			w_collect_annotations(nd.c, scope)
		case .While:
			w_collect_annotations(nd.b, scope)
		case .For:
			w_collect_annotations(nd.c, scope)
		case .Try:
			for blk in ck_try_blocks(nd) {
				w_collect_annotations(blk, scope)
			}
		}
	}
}

w_collect_target :: proc(target: u32, scope: ^W_Scope) {
	if target == 0 {
		return
	}
	tn := nodes[target]
	#partial switch tn.kind {
	case .Name:
		if !w_hidden(tn.a) && .Global_Target not_in tn.flags {
			_ = w_scope_get_create(scope, tn.a, fmt.aprintf("variable '%s'", intern_get(tn.a)), intern_get(tn.a), false)
		}
	case .Tuple_Display, .List_Display:
		for e in list_get(tn.a) {
			w_collect_target(e, scope)
		}
	case .Starred:
		w_collect_target(tn.a, scope)
	}
}

w_collect_locals :: proc(ref: u32, scope: ^W_Scope) {
	for stmt in list_get(ref) {
		nd := nodes[stmt]
		#partial switch nd.kind {
		case .Assign:
			w_collect_target(nd.a, scope)
			for extra in list_get(nd.c) {
				w_collect_target(extra, scope)
			}
		case .Ann_Assign, .Aug_Assign:
			w_collect_target(nd.a, scope)
		case .If:
			w_collect_locals(nd.b, scope)
			w_collect_locals(nd.c, scope)
		case .While:
			w_collect_locals(nd.b, scope)
		case .For:
			w_collect_target(nd.a, scope)
			w_collect_locals(nd.c, scope)
		case .Try:
			for blk in ck_try_blocks(nd) {
				w_collect_locals(blk, scope)
			}
		}
	}
}

w_warn_var_conflict :: proc(v: ^W_Var, vt: ^WType, pos: u32) {
	if w_compatible(v.wtype, vt, false) {
		if w_is_container_kind(v.wtype.kind) && vt != nil && w_is_container_kind(vt.kind) {
			w_alias_union(v.wtype, vt)
		}
		if w_risky(vt) {
			w_note_plan(&w_plan_var_width, pos)
		}
		if w_is_loose_value(vt) {
			if !v.widened {
				v.widened = true
				v.container_alias = w_value_alias_shape(vt)
				k := w_scope_key(v.owner, v.name)
				if !w_var_widened[k] {
					w_var_widened[k] = true
					w_analysis_changed = true
				}
			}
		}
		return
	}
	w_note_plan(&w_plan_var_width, pos)
	if !v.widened {
		v.widened = true
		k := w_scope_key(v.owner, v.name)
		if !w_var_widened[k] {
			w_var_widened[k] = true
			w_analysis_changed = true
		}
	}
	v.container_alias = w_value_alias_shape(vt)
	desc := w_origin_desc(v.origin, v.decl_label, v.wtype)
	w_add_diag(pos, .Annotation, "%s, but %s is assigned here [-Wannotation]", desc, w_type_name(vt))
}

w_warn_field_conflict :: proc(fld: ^W_Field, vt: ^WType, pos: u32) {
	if w_compatible(fld.wtype, vt, false) {
		if w_is_container_kind(fld.wtype.kind) && vt != nil && w_is_container_kind(vt.kind) {
			w_alias_union(fld.wtype, vt)
		}
		if w_risky(vt) && !fld.widened {
			fld.widened = true
			fld.container_alias = w_value_alias_shape(vt)
			k := w_field_key(fld.cid, fld.name)
			if !w_field_widened[k] {
				w_field_widened[k] = true
				w_analysis_changed = true
			}
		}
		return
	}
	if !fld.widened {
		fld.widened = true
		k := w_field_key(fld.cid, fld.name)
		if !w_field_widened[k] {
			w_field_widened[k] = true
			w_analysis_changed = true
		}
	}
	fld.container_alias = w_value_alias_shape(vt)
	desc := w_origin_desc(fld.origin, fld.label, fld.wtype)
	w_add_diag(pos, .Annotation, "%s, but %s is assigned here [-Wannotation]", desc, w_type_name(vt))
}

w_store_target :: proc(target: u32, vt: ^WType, value_pos: u32) {
	if target == 0 {
		return
	}
	tn := nodes[target]
	#partial switch tn.kind {
	case .Name:
		name := tn.a
		if w_hidden(name) {
			return
		}
		scope := w_scopes[len(w_scopes) - 1]
		if .Global_Target in tn.flags && w_module_scope != nil {
			scope = w_module_scope // `global x`, and the module body that runs in its init function: the module variable, not a local of the function
		}
		v := w_scope_get_create(scope, name, fmt.aprintf("variable '%s'", intern_get(name)), intern_get(name), false)
		if v.declared {
			w_warn_var_conflict(v, vt, tn.pos)
		} else if !v.is_param {
			w_note_untyped_var(v, vt, tn.pos)
		}
	case .Attribute:
		obj := w_expr(tn.a)
		attr_pos := w_attr_name_pos(target)
		if obj != nil && obj.kind == .Instance {
			cid := int(obj.cls)
			fld := w_get_or_create_field(cid, tn.b)
			if fld.declared {
				w_warn_field_conflict(fld, vt, attr_pos)
			} else {
				w_note_untyped_field(fld, vt, attr_pos)
			}
		} else if obj != nil && obj.kind == .Class_Obj {
			fld := w_find_field(int(obj.cls), tn.b)
			if fld != nil && fld.declared {
				w_warn_field_conflict(fld, vt, attr_pos)
			}
		}
	case .Subscript:
		obj := w_expr(tn.a)
		idx_t := w_expr(tn.b)
		rshape := w_receiver_shape(obj)
		if rshape != nil && nodes[tn.b].kind != .Slice {
			if rshape.kind == .List {
				w_container_store_value(rshape, rshape.elem, vt, value_pos, "stored")
			} else if rshape.kind == .Dict {
				w_container_store_value(rshape, rshape.key, idx_t, nodes[tn.b].pos, "used as a key")
				w_container_store_value(rshape, rshape.val, vt, value_pos, "stored")
			}
		}
	case .Tuple_Display, .List_Display:
		for e in list_get(tn.a) {
			w_store_target(e, wn_unknown, value_pos)
		}
	case .Starred:
		w_store_target(tn.a, wn_unknown, value_pos)
	}
}

w_note_untyped_return :: proc(state: ^W_Func_State, vt: ^WType, pos: u32) {
	if vt == nil || vt.kind == .Unknown || vt.kind == .Union {
		return
	}
	if len(state.returns) == 0 {
		append(&state.returns, vt)
		return
	}
	for r in state.returns {
		if w_same_kind(r, vt) {
			return
		}
	}
	prev := state.returns[0]
	append(&state.returns, vt)
	if w_warn_options.mixed && !state.mixed_warned {
		state.mixed_warned = true
		w_add_diag(pos, .Mixed, "return value of '%s' holds %s and %s, so it is stored as a tagged value and access is slower [-Wmixed]", state.label, w_type_name(prev), w_type_name(vt))
	}
}

w_check_return :: proc(nd: Node) {
	state := w_cur_state
	if state == nil {
		if nd.a != 0 {
			_ = w_expr(nd.a)
		}
		return
	}
	sig := state.sig
	if sig.is_method && sig.name == w_init_id {
		if nd.a != 0 {
			_ = w_expr(nd.a)
		}
		return
	}
	vt := wn_none
	ret_pos := nd.pos
	if nd.a != 0 {
		vt = w_expr(nd.a)
		ret_pos = nodes[nd.a].pos
	}
	if sig.ret_ann {
		rpos := nodes[sig.node].pos
		if !w_compatible(sig.ret, vt, false) {
			w_note_plan(&w_plan_ret_width, nd.pos)
			w_note_flag(&w_func_ret_loose, rpos)
			w_add_diag(ret_pos, .Annotation, "%s is declared to return %s (line %d), but %s is returned here [-Wannotation]", sig.label, w_type_name(sig.ret), w_line_of(sig.ret_pos), w_type_name(vt))
		} else if w_risky(vt) {
			w_note_plan(&w_plan_ret_width, nd.pos)
			if w_is_loose_value(vt) && w_is_container_kind(sig.ret.kind) {
				w_mark_loose(sig.ret)
			}
			if w_is_loose_value(vt) || ((vt.kind == .Unknown || vt.kind == .Union) && w_node_arbitrary(nd.a)) {
				w_note_flag(&w_func_ret_loose, rpos)
			}
		} else if w_is_container_kind(sig.ret.kind) && vt != nil && w_is_container_kind(vt.kind) {
			w_alias_union(sig.ret, vt)
		}
	} else {
		w_note_untyped_return(state, vt, ret_pos)
	}
}

w_walk_stmt :: proc(s: u32) {
	nd := nodes[s]
	#partial switch nd.kind {
	case .Expr_Stmt:
		_ = w_expr(nd.a)
	case .Assign:
		vt := w_expr(nd.b)
		w_store_target(nd.a, vt, nodes[nd.b].pos)
		for extra in list_get(nd.c) {
			w_store_target(extra, vt, nodes[nd.b].pos)
		}
	case .Ann_Assign:
		tn := nodes[nd.a]
		if tn.kind == .Name && !w_hidden(tn.a) {
			vt: ^WType = wn_unknown
			if nd.c != 0 {
				vt = w_expr(nd.c)
			}
			scope := w_scopes[len(w_scopes) - 1]
			v := w_scope_get_create(scope, tn.a, fmt.aprintf("variable '%s'", intern_get(tn.a)), intern_get(tn.a), false)
			if !v.declared && !v.is_param {
				v.declared = true
				v.wtype = w_annotation(nd.b)
				v.origin = W_Origin{kind = .Annotation, pos = nd.pos}
			}
			if nd.c != 0 && v.declared {
				w_warn_var_conflict(v, vt, tn.pos)
			}
		}
	case .Aug_Assign:
		vt := w_expr(nd.b)
		tn := nodes[nd.a]
		#partial switch tn.kind {
		case .Name:
			if !w_hidden(tn.a) {
				if v, ok := w_lookup_var_opt(tn.a); ok {
					tw := w_var_read_type(v)
					if v.declared {
						tw = v.wtype
					}
					tshape := w_receiver_shape(tw)
					handled := tshape != nil && w_aug_container_check(nd.op, tshape, vt, nodes[nd.b].pos)
					if !handled {
						res := w_binary_type(nd.op, tw, vt)
						if v.declared {
							w_warn_var_conflict(v, res, tn.pos)
						} else if !v.is_param {
							w_note_untyped_var(v, res, tn.pos)
						}
					}
				}
			}
		case .Attribute:
			obj := w_expr(tn.a)
			attr_pos := w_attr_name_pos(nd.a)
			if obj != nil && obj.kind == .Instance {
				fld := w_find_field(int(obj.cls), tn.b)
				tw := w_field_read_type(int(obj.cls), tn.b)
				if fld != nil && fld.declared {
					tw = fld.wtype
				}
				tshape := w_receiver_shape(tw)
				handled := tshape != nil && w_aug_container_check(nd.op, tshape, vt, nodes[nd.b].pos)
				if !handled {
					res := w_binary_type(nd.op, tw, vt)
					if fld != nil {
						if fld.declared {
							w_warn_field_conflict(fld, res, attr_pos)
						} else {
							w_note_untyped_field(fld, res, attr_pos)
						}
					}
				}
			}
		case .Subscript:
			obj := w_expr(tn.a)
			_ = w_expr(tn.b)
			rshape := w_receiver_shape(obj)
			if rshape != nil && nodes[tn.b].kind != .Slice {
				target: ^WType = nil
				if rshape.kind == .List {
					target = rshape.elem
				} else if rshape.kind == .Dict {
					target = rshape.val
				}
				if target != nil {
					tshape := w_receiver_shape(target)
					handled := tshape != nil && w_aug_container_check(nd.op, tshape, vt, nodes[nd.b].pos)
					if !handled {
						res := w_binary_type(nd.op, target, vt)
						if res != nil && (res.kind != .Unknown || res.loose) {
							if !w_compatible(target, res, false) {
								w_container_conflict(rshape, res, nodes[nd.b].pos, "stored")
								w_mark_loose(rshape)
							} else if w_is_loose_value(res) {
								w_mark_loose(rshape)
							} else if w_is_container_kind(target.kind) && w_is_container_kind(res.kind) {
								w_alias_union(target, res)
							}
						}
					}
				}
			}
		}
	case .If:
		_ = w_expr(nd.a)
		w_walk_stmts(nd.b)
		w_walk_stmts(nd.c)
	case .While:
		_ = w_expr(nd.a)
		w_walk_stmts(nd.b)
	case .For:
		elem := w_iter_elem_node(nd.b)
		w_store_target(nd.a, elem, nodes[nd.a].pos)
		w_walk_stmts(nd.c)
	case .Return:
		w_check_return(nd)
	case .Assert:
		_ = w_expr(nd.a)
		if nd.b != 0 {
			_ = w_expr(nd.b)
		}
	case .Del:
		for t in list_get(nd.a) {
			tn := nodes[t]
			if tn.kind == .Attribute {
				_ = w_expr(tn.a)
			} else if tn.kind == .Subscript {
				_ = w_expr(tn.a)
				_ = w_expr(tn.b)
			} else if tn.kind == .Name {
				_ = w_expr(t)
			}
		}
	case .Break, .Continue, .Pass, .Import, .Import_From:
	case .Raise:
		if nd.a != 0 {
			_ = w_expr(nd.a)
		}
		if nd.b != 0 {
			_ = w_expr(nd.b)
		}
	case .Try:
		w_walk_stmts(nd.a)
		for h in list_get(nd.b) {
			if nodes[h].a != 0 {
				_ = w_expr(nodes[h].a)
			}
			w_walk_stmts(nodes[h].c)
		}
		w_walk_stmts(nd.c)
		w_walk_stmts(nd.d)
	case .Class_Def, .Func_Def:
	}
}

w_walk_stmts :: proc(ref: u32) {
	for stmt in list_get(ref) {
		w_walk_stmt(stmt)
	}
}

w_check_function :: proc(node: u32, cid: int, sig: ^W_Func) {
	saved_state := w_cur_state
	state := new(W_Func_State)
	state.sig = sig
	state.label = sig.label
	state.returns = make([dynamic]^WType, 0, 4, context.allocator)
	w_cur_state = state

	scope := w_new_scope(node)
	append(&w_scopes, scope)
	for i in 0 ..< len(sig.params) {
		p := sig.params[i]
		label := fmt.aprintf("parameter '%s'", intern_get(p.name))
		v := w_scope_get_create(scope, p.name, label, label, true)
		if cid >= 0 && i == 0 {
			v.declared = true
			v.wtype = w_instance_type(cid)
			v.origin = W_Origin{}
		} else {
			v.is_param = true
			if p.ann != nil {
				v.declared = true
				v.wtype = p.ann
				v.origin = W_Origin{kind = .Annotation, pos = p.ann_pos}
			} else {
				v.declared = false
				v.wtype = wn_unknown
			}
		}
	}
	w_collect_annotations(nodes[node].c, scope)
	w_collect_locals(nodes[node].c, scope)
	w_walk_stmts(nodes[node].c)
	pop(&w_scopes)
	w_cur_state = saved_state
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

w_run_pass :: proc() {
	w_class_ids = make(map[u32]int, 8)
	w_class_inst = make(map[int]^WType, 8)
	w_class_obj = make(map[int]^WType, 8)
	w_funcs = make(map[u32]^W_Func, 32)
	w_func_dup = make(map[u32]bool, 4)
	w_func_of_node = make(map[u32]^W_Func, 32)
	w_methods = make(map[u64]^W_Func, 16)
	w_method_of_node = make(map[u32]^W_Func, 16)
	w_fields = make(map[u64]^W_Field, 32)
	w_scopes = make([dynamic]^W_Scope, 0, 4, context.allocator)
	if len(w_cache) < len(nodes) {
		w_cache = make([]^WType, len(nodes))
	} else {
		mem.zero_slice(w_cache)
	}
	w_diags = make([dynamic]W_Diag, 0, 8, context.allocator)
	w_diag_keys = make(map[u64]bool, 16)
	w_module_nodes = make([dynamic]u32, 0, 32, context.allocator)
	w_method_nodes = make([dynamic]W_Method_Node, 0, 16, context.allocator)
	w_math_aliases = make(map[u32]bool, 4)
	w_math_consts = make(map[u32]bool, 8)
	w_math_fns = make(map[u32]Math_Fn, 8)
	w_init_id = intern("__init__")

	w_build_classes_and_funcs()
	w_build_fields()

	w_module_scope = w_new_scope()
	append(&w_scopes, w_module_scope)
	w_collect_annotations(nodes[module_root].a, w_module_scope)
	for stmt in list_get(nodes[module_root].a) {
		nd := nodes[stmt]
		if nd.kind == .Func_Def {
			continue
		}
		if nd.kind == .Class_Def {
			for member in list_get(nd.b) {
				if f, ok := w_method_of_node[member]; ok {
					cid, has := w_class_ids[nd.a]
					if has {
						w_check_function(member, cid, f)
					}
				}
			}
			continue
		}
		w_walk_stmt(stmt)
	}

	for node in w_module_nodes {
		f, ok := w_func_of_node[node]
		if ok {
			w_check_function(node, -1, f)
		}
	}
}

warnings_prepare :: proc() {
	if wn_unknown == nil {
		wn_unknown = w_new_type(.Unknown)
		wn_none = w_new_type(.None)
		wn_bool = w_new_type(.Bool)
		wn_int = w_new_type(.Int)
		wn_float = w_new_type(.Float)
		wn_str = w_new_type(.Str)
		wn_type_obj = w_new_type(.Type_Obj)
		wn_loose = w_new_type(.Unknown)
		wn_loose.loose = true
	}
	w_uf = make(map[^WType]^WType)
	w_loose_roots = make(map[^WType]bool)
	w_persistent_shapes = make(map[^WType]bool)
	w_anno_cache = make([]^WType, len(nodes))
	w_cache = nil
	w_var_widened = make(map[u64]bool)
	w_var_tainted = make(map[u64]bool)
	w_field_widened = make(map[u64]bool)
	w_field_tainted = make(map[u64]bool)
	w_func_return_value = make(map[u32]bool)
	w_func_ret_loose = make(map[u32]bool)
	w_plan_var_width = make(map[u32]bool, 16)
	w_plan_arg_width = make(map[u32]bool, 16)
	w_plan_ret_width = make(map[u32]bool, 16)
	for _ in 0 ..< 12 {
		w_analysis_changed = false
		w_run_pass()
		if !w_analysis_changed {
			break
		}
	}
	w_sort_diags()
}

warnings_run :: proc() -> int {
	if w_warn_options.off {
		return 0
	}
	if len(w_diags) == 0 {
		return 0
	}
	for d in w_diags {
		w_print_diag(d, w_warn_options.error)
	}
	return len(w_diags)
}
