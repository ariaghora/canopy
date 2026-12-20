package main

import "core:strings"

// Splitting the emitted C into one file per Python module (docs/DESIGN.md, "Faster builds").
//
// emit_c writes the whole program as one C text. split_program cuts that text into top-level items and gives each
// definition (function or variable) to the file of the module whose name it carries (`__canopy_m<N>_` in the C name,
// `canopy_m<N>_` for the module's start-up function; no tag means the main file, module 0). Every file starts with the
// runtime header and then holds, from the declarations of the whole program, exactly those that the file mentions
// (directly or through the types of the others): struct definitions, function prototypes and `extern` variables.
// The `static` of every function and variable is dropped, because another file may use it.
//
// Why this is safe: where an item goes cannot change what the program does, only how much each file holds, and the
// file that is compiled is exactly the text that its cache key hashes (src/cache.odin), so no object is ever reused for
// a different text. The text that emit_c makes has a regular shape, and anything this file does not recognise
// (a preprocessor line other than #include, #pragma, #define and #undef, a typedef, a declaration over several lines,
// a function pointer variable, ...) makes split_program return ok = false: the driver then compiles the program as one
// file, as it always did.

Split_Unit :: struct {
	owner: int, // index of the module whose code this file holds (0: the main file)
	text:  string, // the whole C file
	full_text: string, // the file with every declaration it mentions, when that differs from `text` ("" otherwise)
}

Split_Kind :: enum {
	Type, // a struct definition: only in the declarations
	Proto, // a prototype that has no body here: only in the declarations
	Func, // a function with its body
	Var, // a variable with its definition
}

Split_Item :: struct {
	kind:  Split_Kind,
	name:  string, // the declared name
	owner: int,
	body:  string, // the text that goes into the file of its owner (Func and Var), else ""
	decl:  string, // the declaration that other files see
}

Split_Decl :: struct {
	name:     string,
	text:     string,
	mentions: []string, // the identifiers of `text`
	droppable: bool, // a variable or function of the main file (`py_...`): the file of another module does not need it
}

split_parse_tag_num :: proc(name: string, marker: string, require_underscore: bool) -> (val: int, ok: bool) {
	at := strings.index(name, marker)
	if at < 0 {
		return 0, false
	}
	i := at + len(marker)
	n := 0
	digits := 0
	for i < len(name) && name[i] >= '0' && name[i] <= '9' {
		n = n * 10 + int(name[i] - '0')
		digits += 1
		i += 1
		if digits > 9 {
			return 0, false
		}
	}
	if digits == 0 {
		return 0, false
	}
	if require_underscore {
		if i >= len(name) || name[i] != '_' {
			return 0, false
		}
	} else if i < len(name) && name[i] != '_' {
		return 0, false
	}
	return n, true
}

// The module index owning a C name: `canopy_m<tag>_`, `canopy_init_m<tag>`, `canopy_started_m<tag>` resolve via
// ld_tag_owner; `canopy_getmod_<mi>` and `canopy_modobj_<mi>` resolve directly to module index `mi`; anything else
// belongs to the main file (module 0).
split_tag_owner :: proc(name: string) -> int {
	if n, ok := split_parse_tag_num(name, "canopy_m", true); ok {
		if owner, found := ld_tag_owner[n]; found {
			return owner
		}
		return 0
	}
	if n, ok := split_parse_tag_num(name, "canopy_init_m", false); ok {
		if owner, found := ld_tag_owner[n]; found {
			return owner
		}
		return 0
	}
	if n, ok := split_parse_tag_num(name, "canopy_started_m", false); ok {
		if owner, found := ld_tag_owner[n]; found {
			return owner
		}
		return 0
	}
	if n, ok := split_parse_tag_num(name, "canopy_getmod_", false); ok {
		if n > 0 && n < len(ld_modules) {
			return n
		}
		return 0
	}
	if n, ok := split_parse_tag_num(name, "canopy_modobj_", false); ok {
		if n > 0 && n < len(ld_modules) {
			return n
		}
		return 0
	}
	return 0
}

// Shared global tables whose array length grows with the main file: omit the array bound from `extern` declarations
// so adding a string, cached name, or IC site in the main file never changes the headers of imported module TUs.
split_extern_head :: proc(name, head: string) -> string {
	if name != "canopy_sbox" && name != "canopy_nm" && name != "canopy_aic" && name != "canopy_sic" && name != "canopy_cic" {
		return head
	}
	lb := strings.index_byte(head, '[')
	rb := strings.last_index_byte(head, ']')
	if lb < 0 || rb <= lb {
		return head
	}
	return strings.concatenate({head[:lb + 1], head[rb:]})
}

split_ident_byte :: proc(c: u8) -> bool {
	return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
}

// The distinct identifiers of `text` (a word may sit inside a string or a comment: that only adds a declaration).
split_idents :: proc(text: string, allocator := context.allocator) -> []string {
	seen := make(map[string]struct{}, 16, context.temp_allocator)
	out := make([dynamic]string, 0, 16, allocator)
	i := 0
	for i < len(text) {
		c := text[i]
		if split_ident_byte(c) && !(c >= '0' && c <= '9') {
			start := i
			for i < len(text) && split_ident_byte(text[i]) {
				i += 1
			}
			word := text[start:i]
			if word not_in seen {
				seen[word] = {}
				append(&out, word)
			}
		} else if c >= '0' && c <= '9' {
			for i < len(text) && split_ident_byte(text[i]) {
				i += 1
			}
		} else {
			i += 1
		}
	}
	return out[:]
}

// The identifier that ends `text` before trailing spaces ("", when there is none).
split_last_ident :: proc(text: string) -> string {
	end := len(text)
	for end > 0 && text[end - 1] == ' ' {
		end -= 1
	}
	start := end
	for start > 0 && split_ident_byte(text[start - 1]) {
		start -= 1
	}
	if start == end || (text[start] >= '0' && text[start] <= '9') {
		return ""
	}
	return text[start:end]
}

// The name of a variable declared by `head` (`rt_val *py_x`, `const char *const py_x__pn[]`, `rt_val py_x[2]`).
split_var_name :: proc(head: string) -> string {
	end := strings.index_byte(head, '[')
	if end < 0 {
		end = len(head)
	}
	return split_last_ident(head[:end])
}

split_unstatic :: proc(line: string) -> string {
	if strings.has_prefix(line, "static ") {
		return line[len("static "):]
	}
	return line
}

split_non_main_untagged :: proc() -> map[string]struct{} {
	out := make(map[string]struct{})
	if !source_is_combined {
		return out
	}
	for s, sid in symbols {
		if (s.kind != .Global && s.kind != .Func && s.kind != .Class) || s.node == 0 || int(s.node) >= len(nodes) {
			continue
		}
		if unit_of_pos(nodes[s.node].pos) == 0 {
			continue
		}
		nm := intern_get(s.name)
		if split_tag_owner(nm) != 0 {
			continue
		}
		out[strings.concatenate({"py_", nm})] = {}
		if s.needs_set_flag {
			out[em_flag_name(u32(sid))] = {}
		}
	}
	return out
}

split_is_droppable :: proc(it: Split_Item, non_main: map[string]struct{}) -> bool {
	if it.owner != 0 || it.kind == .Type || !strings.has_prefix(it.name, "py_") {
		return false
	}
	if strings.has_prefix(it.name, "py___canopy_") ||
		strings.has_prefix(it.name, "py___comp_") ||
		strings.has_prefix(it.name, "py___genexpr_") ||
		strings.has_prefix(it.name, "py___ge_") {
		return false
	}
	return it.name not_in non_main
}

split_add_decl :: proc(pool: ^[dynamic]Split_Decl, by_name: ^map[string][dynamic]int, seen: ^map[string]struct{}, name, text: string, droppable: bool) {
	if text in seen^ {
		return
	}
	seen[text] = {}
	append(pool, Split_Decl{name = name, text = text, droppable = droppable})
	if name not_in by_name^ {
		by_name[name] = make([dynamic]int)
	}
	list := &by_name[name]
	append(list, len(pool) - 1)
}

Split_Mentions_Ctx :: struct {
	pool: []Split_Decl,
}

split_mentions_worker :: proc(worker_id: int, start: int, end: int, user_data: rawptr) {
	_ = worker_id
	ctx := (^Split_Mentions_Ctx)(user_data)
	for i in start ..< end {
		ctx.pool[i].mentions = split_idents(ctx.pool[i].text, context.allocator)
	}
}

Split_Units_Ctx :: struct {
	preamble:      []string,
	items:         []Split_Item,
	pool:          []Split_Decl,
	by_name:       ^map[string][dynamic]int,
	owners:        []int,
	owner_buckets: [][]int,
	out:           []Split_Unit,
}

split_build_unit_text :: proc(
	preamble: []string,
	pool: []Split_Decl,
	by_name: ^map[string][dynamic]int,
	body_idents: []string,
	body_text: string,
	o: int,
	drop_main: bool,
) -> (text: string, saw_droppable: bool) {
	need := make([]bool, len(pool), context.temp_allocator)
	visited := make(map[string]struct{}, len(body_idents) * 2 + 16, context.temp_allocator)
	work := make([dynamic]string, 0, len(body_idents) + 32, context.temp_allocator)
	append(&work, ..body_idents)
	for len(work) > 0 {
		tok := pop(&work)
		if tok in visited {
			continue
		}
		visited[tok] = {}
		if list, found := by_name[tok]; found {
			for idx in list {
				if !need[idx] {
					if drop_main && o != 0 && pool[idx].droppable {
						continue
					}
					need[idx] = true
					if pool[idx].droppable {
						saw_droppable = true
					}
					append(&work, ..pool[idx].mentions)
				}
			}
		}
	}
	cap_hint := len(body_text) + 256
	for d, idx in pool {
		if need[idx] {
			cap_hint += len(d.text) + 1
		}
	}
	file := strings.builder_make_len_cap(0, cap_hint, context.allocator)
	for l in preamble {
		strings.write_string(&file, l)
		strings.write_string(&file, "\n")
	}
	strings.write_string(&file, "\n")
	for d, idx in pool {
		if need[idx] {
			strings.write_string(&file, d.text)
			strings.write_string(&file, "\n")
		}
	}
	strings.write_string(&file, "\n")
	strings.write_string(&file, body_text)
	return strings.to_string(file), saw_droppable
}

split_units_worker :: proc(worker_id: int, start: int, end: int, user_data: rawptr) {
	_ = worker_id
	ctx := (^Split_Units_Ctx)(user_data)
	for oi in start ..< end {
		o := ctx.owners[oi]
		bucket := ctx.owner_buckets[oi]
		body_cap := 0
		for item_idx in bucket {
			body_cap += len(ctx.items[item_idx].body)
		}
		body := strings.builder_make_len_cap(0, body_cap, context.temp_allocator)
		for item_idx in bucket {
			strings.write_string(&body, ctx.items[item_idx].body)
		}
		body_text := strings.to_string(body)
		body_idents := split_idents(body_text, context.temp_allocator)

		text0, saw_droppable := split_build_unit_text(ctx.preamble, ctx.pool, ctx.by_name, body_idents, body_text, o, false)
		if o == 0 || !saw_droppable {
			ctx.out[oi] = Split_Unit{owner = o, text = text0}
		} else {
			text1, _ := split_build_unit_text(ctx.preamble, ctx.pool, ctx.by_name, body_idents, body_text, o, true)
			if text0 == text1 {
				ctx.out[oi] = Split_Unit{owner = o, text = text0}
			} else {
				ctx.out[oi] = Split_Unit{owner = o, text = text1, full_text = text0}
			}
		}
	}
}

// Cut `c_text` into one file per module. ok = false: the text has a shape that is not handled, compile it as one file.
split_program :: proc(c_text: string) -> (units: []Split_Unit, ok: bool) {
	lines := strings.split_lines(c_text)
	preamble := make([dynamic]string)
	items := make([dynamic]Split_Item)
	front := make([dynamic]string) // `#define` lines and comments that wait for the item they belong to
	i := 0
	for i < len(lines) {
		if (len(items) & 255) == 0 && progress_stage_due() {
			progress_stage_update("splitting C (%d/%d lines)", i, len(lines))
		}
		line := lines[i]
		if line == "" {
			i += 1
			continue
		}
		if strings.has_prefix(line, "#include") || strings.has_prefix(line, "#pragma") || strings.has_prefix(line, "#define RT_SINGLE_THREADED") {
			if len(items) > 0 || len(front) > 0 {
				return nil, false
			}
			append(&preamble, line)
			i += 1
			continue
		}
		if strings.has_prefix(line, "#define") {
			append(&front, line)
			i += 1
			continue
		}
		if strings.has_prefix(line, "#undef") {
			// the macros of a function end after it
			if len(items) == 0 || items[len(items) - 1].body == "" || len(front) > 0 {
				return nil, false
			}
			last := &items[len(items) - 1]
			last.body = strings.concatenate({last.body, line, "\n"})
			i += 1
			continue
		}
		if strings.has_prefix(line, "#") || strings.has_prefix(line, "}") || line[0] == ' ' || line[0] == '\t' {
			return nil, false
		}
		if strings.has_prefix(line, "/*") {
			if !strings.contains(line, "*/") {
				return nil, false
			}
			append(&front, line)
			i += 1
			continue
		}
		sig := split_unstatic(line)
		end := i // the last line of the item
		is_block := strings.has_suffix(sig, "{")
		if is_block {
			end = i + 1
			for end < len(lines) && !strings.has_prefix(lines[end], "}") {
				end += 1
			}
			if end >= len(lines) {
				return nil, false
			}
		} else if !strings.has_suffix(sig, ";") {
			return nil, false
		}
		item: Split_Item
		switch {
		case is_block && strings.has_prefix(sig, "struct ") && strings.has_suffix(sig, " {") && strings.count(sig, " ") == 2:
			if lines[end] != "};" {
				return nil, false
			}
			item = Split_Item {
				kind = .Type,
				name = sig[len("struct "):len(sig) - 2],
				decl = strings.join(lines[i:end + 1], "\n"),
			}
		case is_block && strings.has_suffix(sig, ") {"):
			p := strings.index_byte(sig, '(')
			if p < 0 || p + 1 >= len(sig) || sig[p + 1] == '*' {
				return nil, false
			}
			name := split_last_ident(sig[:p])
			if name == "" {
				return nil, false
			}
			parts := make([dynamic]string)
			append(&parts, ..front[:])
			append(&parts, sig)
			append(&parts, ..lines[i + 1:end + 1])
			item = Split_Item {
				kind  = .Func,
				name  = name,
				body  = strings.concatenate({strings.join(parts[:], "\n"), "\n"}),
				decl  = strings.concatenate({sig[:len(sig) - 2], ";"}),
			}
			clear(&front)
		case is_block && strings.has_suffix(sig, " = {"):
			head := sig[:len(sig) - len(" = {")]
			name := split_var_name(head)
			if name == "" || strings.contains(head, "(") || !strings.has_suffix(lines[end], ";") {
				return nil, false
			}
			parts := make([dynamic]string)
			append(&parts, ..front[:])
			append(&parts, sig)
			append(&parts, ..lines[i + 1:end + 1])
			item = Split_Item {
				kind = .Var,
				name = name,
				body = strings.concatenate({strings.join(parts[:], "\n"), "\n"}),
				decl = strings.concatenate({"extern ", split_extern_head(name, head), ";"}),
			}
			clear(&front)
		case !is_block:
			p := strings.index_byte(sig, '(')
			eq := strings.index(sig, " = ")
			if eq >= 0 {
				head := sig[:eq]
				name := split_var_name(head)
				if name == "" || strings.contains(head, "(") {
					return nil, false
				}
				parts := make([dynamic]string)
				append(&parts, ..front[:])
				append(&parts, sig)
				item = Split_Item {
					kind = .Var,
					name = name,
					body = strings.concatenate({strings.join(parts[:], "\n"), "\n"}),
					decl = strings.concatenate({"extern ", split_extern_head(name, head), ";"}),
				}
				clear(&front)
			} else if p >= 0 && strings.has_suffix(sig, ");") {
				if p + 1 >= len(sig) || sig[p + 1] == '*' {
					return nil, false
				}
				name := split_last_ident(sig[:p])
				if name == "" {
					return nil, false
				}
				item = Split_Item{kind = .Proto, name = name, decl = sig}
			} else {
				head := sig[:len(sig) - 1]
				name := split_var_name(head)
				if name == "" || p >= 0 {
					return nil, false
				}
				parts := make([dynamic]string)
				append(&parts, ..front[:])
				append(&parts, sig)
				item = Split_Item {
					kind = .Var,
					name = name,
					body = strings.concatenate({strings.join(parts[:], "\n"), "\n"}),
					decl = strings.concatenate({"extern ", split_extern_head(name, head), ";"}),
				}
				clear(&front)
			}
		case:
			return nil, false
		}
		// comments in front of a declaration are dropped; a macro there would change the next item
		for f in front {
			if strings.has_prefix(f, "#") {
				return nil, false
			}
		}
		clear(&front)
		item.owner = split_tag_owner(item.name)
		if source_is_combined && item.kind == .Var && item.name == "canopy_sbox" {
			item.owner = -2
		}
		append(&items, item)
		i = end + 1
	}
	if len(front) > 0 || len(preamble) == 0 {
		return nil, false
	}

	pool := make([dynamic]Split_Decl, 0, len(items))
	by_name := make(map[string][dynamic]int, len(items))
	seen_decl := make(map[string]struct{}, len(items))
	owner_map := make(map[int][dynamic]int)
	non_main := split_non_main_untagged()
	owner_map[0] = make([dynamic]int)
	for it, idx in items {
		split_add_decl(&pool, &by_name, &seen_decl, it.name, it.decl, split_is_droppable(it, non_main))
		if it.kind == .Func || it.kind == .Var {
			if it.owner not_in owner_map {
				owner_map[it.owner] = make([dynamic]int)
			}
			b := &owner_map[it.owner]
			append(b, idx)
		}
	}
	owners := make([]int, len(owner_map))
	oi_k := 0
	for o in owner_map {
		owners[oi_k] = o
		oi_k += 1
	}
	slice_sort_ints(owners)

	owner_buckets := make([][]int, len(owners))
	for o, oi in owners {
		owner_buckets[oi] = owner_map[o][:]
	}

	mentions_ctx := Split_Mentions_Ctx{pool = pool[:]}
	par_for(len(pool), 256, 64, .Stage, &mentions_ctx, split_mentions_worker)

	out := make([]Split_Unit, len(owners))
	if progress_mode != .Off && len(owners) > 1 {
		progress_stage_update("splitting %d modules", len(owners))
	}
	units_ctx := Split_Units_Ctx {
		preamble      = preamble[:],
		items         = items[:],
		pool          = pool[:],
		by_name       = &by_name,
		owners        = owners,
		owner_buckets = owner_buckets,
		out           = out,
	}
	par_for(len(owners), 4, 1, .Persist, &units_ctx, split_units_worker)
	par_reset_stage()
	return out, true
}

slice_sort_ints :: proc(a: []int) {
	for i in 1 ..< len(a) {
		j := i
		for j > 0 && a[j - 1] > a[j] {
			a[j - 1], a[j] = a[j], a[j - 1]
			j -= 1
		}
	}
}
