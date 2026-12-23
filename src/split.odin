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
	owner:     int, // index of the module whose code this file holds (0: the main file, -2: canopy_sbox)
	init_only: bool, // true when the unit defines only data/variables and module init helpers (no user functions)
	text:      string, // the whole C file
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
	name:          string,
	text:          string,
	mention_decls: []int, // indices into `pool` directly referenced by `text`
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

// Fast lookup table: 0 = non-ident, 1 = ident-start ([A-Za-z_]), 2 = digit ([0-9]).
split_ident_table: [256]u8
split_ident_table_ready: bool

split_ensure_ident_table :: proc() {
	if split_ident_table_ready {
		return
	}
	for c in 'a' ..= 'z' {
		split_ident_table[u8(c)] = 1
	}
	for c in 'A' ..= 'Z' {
		split_ident_table[u8(c)] = 1
	}
	split_ident_table['_'] = 1
	for c in '0' ..= '9' {
		split_ident_table[u8(c)] = 2
	}
	split_ident_table_ready = true
}

// Collect distinct `pool` indices referenced by identifiers in `text`, skipping C string literals and
// using the exact 2-byte prefix filter `prefix2` to reject ~85% of non-pool identifiers in 1 cycle.
split_scan_pool_refs :: proc(
	text: string,
	by_name: ^map[string][dynamic]int,
	prefix2: []bool,
	min_len: int,
	seen_pool: []bool,
	out: ^[dynamic]int,
) {
	tbl := &split_ident_table
	n := len(text)
	i := 0
	for i < n {
		c := text[i]
		kind := tbl[c]
		if kind == 1 {
			start := i
			i += 1
			for i < n && tbl[text[i]] != 0 {
				i += 1
			}
			wlen := i - start
			if wlen >= min_len {
				p2 := (u32(c) << 8) | (u32(text[start + 1]) if wlen >= 2 else 0)
				if prefix2[p2] {
					word := text[start:i]
					if list, found := by_name[word]; found {
						for idx in list {
							if !seen_pool[idx] {
								seen_pool[idx] = true
								append(out, idx)
							}
						}
					}
				}
			}
		} else if c == '"' {
			// Skip C string literal contents (cannot contain C declaration references).
			i += 1
			for i < n {
				sc := text[i]
				if sc == '\\' {
					i += 2
				} else if sc == '"' {
					i += 1
					break
				} else {
					i += 1
				}
			}
		} else if kind == 2 {
			i += 1
			for i < n && tbl[text[i]] != 0 {
				i += 1
			}
		} else {
			i += 1
		}
	}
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
		if s.kind == .Global && len(em_sym_live) == len(symbols) && !em_sym_live[sid] {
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
	pool:    []Split_Decl,
	by_name: ^map[string][dynamic]int,
	prefix2: []bool,
	min_len: int,
}

split_mentions_worker :: proc(worker_id: int, start: int, end: int, user_data: rawptr) {
	_ = worker_id
	ctx := (^Split_Mentions_Ctx)(user_data)
	tbl := &split_ident_table
	deps := make([dynamic]int, 0, 16, context.temp_allocator)
	for i in start ..< end {
		clear(&deps)
		text := ctx.pool[i].text
		n := len(text)
		p := 0
		for p < n {
			c := text[p]
			kind := tbl[c]
			if kind == 1 {
				s := p
				p += 1
				for p < n && tbl[text[p]] != 0 {
					p += 1
				}
				wlen := p - s
				if wlen >= ctx.min_len {
					p2 := (u32(c) << 8) | (u32(text[s + 1]) if wlen >= 2 else 0)
					if ctx.prefix2[p2] {
						word := text[s:p]
						if list, found := ctx.by_name[word]; found {
							for idx in list {
								if idx == i {
									continue
								}
								dup := false
								for prev in deps {
									if prev == idx {
										dup = true
										break
									}
								}
								if !dup {
									append(&deps, idx)
								}
							}
						}
					}
				}
			} else if kind == 2 {
				p += 1
				for p < n && tbl[text[p]] != 0 {
					p += 1
				}
			} else {
				p += 1
			}
		}
		if len(deps) > 0 {
			out := make([]int, len(deps), context.allocator)
			copy(out, deps[:])
			ctx.pool[i].mention_decls = out
		}
	}
}

Split_Units_Ctx :: struct {
	preamble:      []string,
	items:         []Split_Item,
	pool:          []Split_Decl,
	by_name:       ^map[string][dynamic]int,
	prefix2:       []bool,
	min_len:       int,
	owners:        []int,
	owner_buckets: [][]int,
	out:           []Split_Unit,
}

split_build_unit_text :: proc(
	preamble: []string,
	pool: []Split_Decl,
	seed_decls: []int,
	body_text: string,
	o: int,
	drop_main: bool,
) -> (text: string, saw_droppable: bool) {
	need := make([]bool, len(pool), context.temp_allocator)
	work := make([dynamic]int, 0, len(seed_decls) + 32, context.temp_allocator)
	for idx in seed_decls {
		if need[idx] {
			continue
		}
		if drop_main && o != 0 && pool[idx].droppable {
			continue
		}
		need[idx] = true
		if pool[idx].droppable {
			saw_droppable = true
		}
		append(&work, idx)
	}
	for len(work) > 0 {
		idx := pop(&work)
		for dep in pool[idx].mention_decls {
			if !need[dep] {
				if drop_main && o != 0 && pool[dep].droppable {
					continue
				}
				need[dep] = true
				if pool[dep].droppable {
					saw_droppable = true
				}
				append(&work, dep)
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
	seen_pool := make([]bool, len(ctx.pool), context.temp_allocator)
	seed_decls := make([dynamic]int, 0, 128, context.temp_allocator)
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
		clear(&seed_decls)
		split_scan_pool_refs(body_text, ctx.by_name, ctx.prefix2, ctx.min_len, seen_pool, &seed_decls)
		for idx in seed_decls {
			seen_pool[idx] = false
		}

		init_only := o != 0
		if init_only {
			for item_idx in bucket {
				it := ctx.items[item_idx]
				if it.kind == .Func {
					if !strings.has_prefix(it.name, "canopy_init_m") && !strings.has_prefix(it.name, "canopy_getmod_") {
						init_only = false
						break
					}
				}
			}
		}

		text0, saw_droppable := split_build_unit_text(ctx.preamble, ctx.pool, seed_decls[:], body_text, o, false)
		if o == 0 || !saw_droppable {
			ctx.out[oi] = Split_Unit{owner = o, init_only = init_only, text = text0}
		} else {
			text1, _ := split_build_unit_text(ctx.preamble, ctx.pool, seed_decls[:], body_text, o, true)
			if text0 == text1 {
				ctx.out[oi] = Split_Unit{owner = o, init_only = init_only, text = text0}
			} else {
				ctx.out[oi] = Split_Unit{owner = o, init_only = init_only, text = text1, full_text = text0}
			}
		}
	}
}

// Read the next line starting at `pos` in `s` without allocating. `end_nl` is the byte offset just past '\n' (or len(s)).
split_next_line :: proc(s: string, pos: int) -> (line: string, line_end: int, next_pos: int) {
	n := len(s)
	i := pos
	for i < n && s[i] != '\n' {
		i += 1
	}
	le := i
	if le > pos && s[le - 1] == '\r' {
		le -= 1
	}
	np := i + 1 if i < n else n
	return s[pos:le], le, np
}

// Build a zero-copy slice of `c_text` when `front` is empty and no CRLF conversion is needed; otherwise assemble once.
split_make_body :: proc(c_text: string, front: []string, body_start, body_end: int, had_cr: bool) -> string {
	has_nl := body_end > body_start && c_text[body_end - 1] == '\n'
	if len(front) == 0 && !had_cr && has_nl {
		return c_text[body_start:body_end]
	}
	cap_hint := (body_end - body_start) + 2
	for f in front {
		cap_hint += len(f) + 1
	}
	sb := strings.builder_make_len_cap(0, cap_hint)
	for f in front {
		strings.write_string(&sb, f)
		strings.write_byte(&sb, '\n')
	}
	if !had_cr {
		strings.write_string(&sb, c_text[body_start:body_end])
		if !has_nl {
			strings.write_byte(&sb, '\n')
		}
	} else {
		for k in body_start ..< body_end {
			if c_text[k] != '\r' {
				strings.write_byte(&sb, c_text[k])
			}
		}
		if !has_nl {
			strings.write_byte(&sb, '\n')
		}
	}
	return strings.to_string(sb)
}

// Cut `c_text` into one file per module. ok = false: the text has a shape that is not handled, compile it as one file.
split_program :: proc(c_text: string) -> (units: []Split_Unit, ok: bool) {
	split_ensure_ident_table()
	n_text := len(c_text)
	preamble := make([dynamic]string, 0, 8)
	items := make([dynamic]Split_Item, 0, max(64, n_text / 1024))
	front := make([dynamic]string) // `#define` lines and comments that wait for the item they belong to
	pos := 0
	for pos < n_text {
		if (len(items) & 255) == 0 && progress_stage_due() {
			progress_stage_update("splitting C (%d/%d KB)", pos / 1024, n_text / 1024)
		}
		line_start := pos
		line, line_end, next_pos := split_next_line(c_text, pos)
		if line == "" {
			pos = next_pos
			continue
		}
		if strings.has_prefix(line, "#include") || strings.has_prefix(line, "#pragma") || strings.has_prefix(line, "#define RT_SINGLE_THREADED") {
			if len(items) > 0 || len(front) > 0 {
				return nil, false
			}
			append(&preamble, line)
			pos = next_pos
			continue
		}
		if strings.has_prefix(line, "#define") {
			append(&front, line)
			pos = next_pos
			continue
		}
		if strings.has_prefix(line, "#undef") {
			// the macros of a function end after it
			if len(items) == 0 || items[len(items) - 1].body == "" || len(front) > 0 {
				return nil, false
			}
			last := &items[len(items) - 1]
			last.body = strings.concatenate({last.body, line, "\n"})
			pos = next_pos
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
			pos = next_pos
			continue
		}
		sig := split_unstatic(line)
		body_start := line_start + (len(line) - len(sig))
		had_cr := line_end + 1 < next_pos
		end_line := line
		end_line_end := line_end
		block_next := next_pos
		is_block := strings.has_suffix(sig, "{")
		if is_block {
			cur := next_pos
			found_close := false
			for cur < n_text {
				el, ele, enp := split_next_line(c_text, cur)
				if ele + 1 < enp {
					had_cr = true
				}
				cur = enp
				if len(el) > 0 && el[0] == '}' {
					end_line = el
					end_line_end = ele
					block_next = enp
					found_close = true
					break
				}
			}
			if !found_close {
				return nil, false
			}
		} else if !strings.has_suffix(sig, ";") {
			return nil, false
		}
		item: Split_Item
		switch {
		case is_block && strings.has_prefix(sig, "struct ") && strings.has_suffix(sig, " {") && strings.count(sig, " ") == 2:
			if end_line != "};" {
				return nil, false
			}
			decl_str := c_text[line_start:end_line_end]
			if had_cr {
				decl_str, _ = strings.remove_all(decl_str, "\r")
			}
			item = Split_Item {
				kind = .Type,
				name = sig[len("struct "):len(sig) - 2],
				decl = decl_str,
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
			item = Split_Item {
				kind  = .Func,
				name  = name,
				body  = split_make_body(c_text, front[:], body_start, block_next, had_cr),
				decl  = strings.concatenate({sig[:len(sig) - 2], ";"}),
			}
			clear(&front)
		case is_block && strings.has_suffix(sig, " = {"):
			head := sig[:len(sig) - len(" = {")]
			name := split_var_name(head)
			if name == "" || strings.contains(head, "(") || !strings.has_suffix(end_line, ";") {
				return nil, false
			}
			item = Split_Item {
				kind = .Var,
				name = name,
				body = split_make_body(c_text, front[:], body_start, block_next, had_cr),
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
				item = Split_Item {
					kind = .Var,
					name = name,
					body = split_make_body(c_text, front[:], body_start, block_next, had_cr),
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
				item = Split_Item {
					kind = .Var,
					name = name,
					body = split_make_body(c_text, front[:], body_start, block_next, had_cr),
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
		if source_is_combined && (item.name == "canopy_sbox" || item.name == "canopy_sbox_init") {
			item.owner = -2
		}
		append(&items, item)
		pos = block_next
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
	owners_dyn := make([dynamic]int, 0, len(owner_map))
	for o, b in owner_map {
		if o != 0 && len(b) == 0 {
			continue
		}
		append(&owners_dyn, o)
	}
	owners := owners_dyn[:]
	slice_sort_ints(owners)

	owner_buckets := make([][]int, len(owners))
	for o, oi in owners {
		owner_buckets[oi] = owner_map[o][:]
	}

	prefix2 := make([]bool, 65536, context.temp_allocator)
	min_len := max(int)
	for name in by_name {
		if len(name) == 0 {
			continue
		}
		if len(name) < min_len {
			min_len = len(name)
		}
		p2 := (u32(name[0]) << 8) | (u32(name[1]) if len(name) >= 2 else 0)
		prefix2[p2] = true
	}

	mentions_ctx := Split_Mentions_Ctx{pool = pool[:], by_name = &by_name, prefix2 = prefix2, min_len = min_len}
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
		prefix2       = prefix2,
		min_len       = min_len,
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
