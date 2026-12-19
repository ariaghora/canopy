package main

// `match` statements (F11): a parser desugaring, no checker or emitter work.
//
//   match SUBJECT:                     __canopy_u1 = SUBJECT
//       case PATTERN if GUARD:  ->     if TEST and GUARD: body
//           body                       elif ...: ...
//
// TEST is one boolean expression that tests the pattern against the hidden name that holds the subject and, as it goes, binds the
// captures with `[name := value]` (a one-element list is true whatever the value is, and `:=` is the walrus of walrus.odin). The
// pieces, each written with fresh nodes (a node is never shared between two parents):
//   literal 1 "s" -1        x == 1                  None True False        x is None
//   capture NAME            [NAME := x]             wildcard _             nothing to test
//   value a.b.C             x == a.b.C              group (p)              p
//   p | q                   (P) or (Q)              p as NAME              P and [NAME := x]
//   [p, *r, q] (p, q) p, q  isinstance(x, list) or isinstance(x, tuple), then len(x) == n (>= n-1 with a star), then each
//                           element as `[h := x[i]]` and its own test (`x[-j]` after the star, `[r := list(x[i:len(x)-j])]`)
//   {"k": p}                isinstance(x, dict) and "k" in x and [h := x["k"]] and P
//   C(p, k=q)               isinstance(x, C) and hasattr(x, "k") and [h := x.k] and Q; a positional pattern is the attribute
//                           named by the class's `__match_args__` (a tuple of str literals in the class body, seen by the parser),
//                           or, for int, str, float, bool, list, tuple, dict, set, frozenset, bytes, bytearray, the subject itself
// A captured name keeps its binding when a later part of the pattern or the guard fails, as in CPython.

Pm_Kind :: enum u8 {
	Other,
	Wild,
	Capture,
}

// A parsed pattern: `test` is its boolean expression (0: always true).
Pm_Pat :: struct {
	test: u32,
	kind: Pm_Kind,
	name: u32, // Capture: the interned name
}

Pm_Elem :: struct {
	star: bool,
	subj: u32, // the hidden name that holds the element
	pat:  Pm_Pat,
}

// class name -> the names of its `__match_args__`, for the classes of the module being parsed
@(thread_local) pm_match_args: map[u32][]u32

pm_reset :: proc() {
	clear(&pm_match_args)
}

pm_note_class :: proc(name: u32, body: u32) {
	for s in list_get(body) {
		sn := nodes[s]
		if sn.kind != .Assign || nodes[sn.a].kind != .Name || intern_get(nodes[sn.a].a) != "__match_args__" {
			continue
		}
		v := nodes[sn.b]
		if v.kind != .Tuple_Display && v.kind != .List_Display {
			return
		}
		items := list_get(v.a)
		ids := make([]u32, len(items))
		for it, i in items {
			if nodes[it].kind != .Str_Lit {
				return
			}
			ids[i] = nodes[it].a
		}
		pm_match_args[name] = ids
		nodes[s] = Node{kind = .Pass, pos = sn.pos} // the class has no run-time attribute of that name: only a class pattern reads it
		return
	}
}

pm_is_builtin_class :: proc(id: u32) -> bool {
	switch intern_get(id) {
	case "bool", "bytearray", "bytes", "complex", "dict", "float", "frozenset", "int", "list", "set", "str", "tuple":
		return true
	}
	return false
}

// ---------------------------------------------------------------------------
// Expression pieces
// ---------------------------------------------------------------------------

pm_name :: proc(pos: u32, id: u32) -> u32 {
	return p_mk(.Name, pos, id)
}

pm_call :: proc(pos: u32, fname: string, args: ..u32) -> u32 {
	return p_mk(.Call, pos, p_mk(.Name, pos, intern(fname)), list_add(args))
}

pm_and :: proc(pos: u32, a: u32, b: u32) -> u32 {
	if a == 0 {
		return b
	}
	if b == 0 {
		return a
	}
	return node_add(Node{kind = .Bool_Op, op = .And, pos = pos, a = a, b = b})
}

pm_or :: proc(pos: u32, a: u32, b: u32) -> u32 {
	if a == 0 || b == 0 {
		return 0
	}
	return node_add(Node{kind = .Bool_Op, op = .Or, pos = pos, a = a, b = b})
}

pm_bind :: proc(pos: u32, id: u32, value: u32) -> u32 {
	have_walrus = true
	w := p_mk(.Walrus, pos, p_mk(.Name, pos, id), value)
	return p_mk(.List_Display, pos, list_add([]u32{w}))
}

pm_cmp :: proc(pos: u32, lhs: u32, op: Op, rhs: u32) -> u32 {
	return p_mk(.Compare, pos, lhs, list_add([]u32{u32(op), rhs}))
}

pm_isinstance :: proc(pos: u32, subj: u32, class_name: string) -> u32 {
	return pm_call(pos, "isinstance", pm_name(pos, subj), pm_name(pos, intern(class_name)))
}

// The test of a sub-pattern whose subject is the value expression `value`, held in the hidden name h when the sub-pattern needs it.
pm_sub :: proc(pos: u32, pat: Pm_Pat, h: u32, value: u32) -> u32 {
	switch pat.kind {
	case .Wild:
		return 0
	case .Capture:
		return pm_bind(pos, pat.name, value)
	case .Other:
		return pm_and(pos, pm_bind(pos, h, value), pat.test)
	}
	return 0
}

pm_add_name :: proc(names: ^[dynamic]u32, id: u32, pos: u32) {
	for n in names^ {
		if n == id {
			p_failf(pos, "multiple assignments to name '%s' in pattern", intern_get(id))
		}
	}
	append(names, id)
}

// ---------------------------------------------------------------------------
// Literals and dotted names
// ---------------------------------------------------------------------------

// A literal at the current token (number, `-` number, string, None, True, False): its expression (0: the token starts no literal) and
// whether it is one of the singletons, which are compared with `is`.
pm_literal :: proc() -> (expr: u32, singleton: bool) {
	pos := p_pos()
	#partial switch p_kind() {
	case .Number:
		expr = p_parse_number()
	case .String:
		for k := p_tok; p_tok_kind(k) == .String; k += 1 {
			if fs_is_fstring(k) {
				p_fail(pos, "patterns may only match literals and attribute lookups")
			}
		}
		expr = p_parse_strings()
	case .Op:
		if p_text() == "-" && p_tok_kind(p_tok + 1) == .Number {
			expr = p_parse_factor()
		}
	case .Name:
		#partial switch p_cur_kw() {
		case .None, .True, .False:
			expr = p_parse_atom()
			singleton = true
		}
	}
	if expr != 0 && !singleton && p_kind() == .Op && (p_text() == "+" || p_text() == "-") {
		op := Op.Add if p_text() == "+" else Op.Sub
		p_advance()
		if p_kind() != .Number || !p_is_imag_text(p_text()) {
			p_fail(p_pos(), "expected imaginary literal after '+' or '-' in pattern")
		}
		imag := p_parse_number()
		expr = node_add(Node{kind = .Binary, op = op, pos = pos, a = expr, b = imag})
	}
	return
}

// NAME ('.' NAME)* at the current token, as a Name / Attribute chain.
pm_dotted :: proc() -> u32 {
	pos := p_pos()
	expr := p_mk(.Name, pos, p_mangle_name(p_expect_ident()))
	for p_is_op(".") {
		p_advance()
		expr = p_mk(.Attribute, pos, expr, p_mangle_name(p_expect_ident()))
	}
	return expr
}

// A mapping key: a literal or a dotted name.
pm_key :: proc() -> u32 {
	pos := p_pos()
	expr, _ := pm_literal()
	if expr != 0 {
		return expr
	}
	if p_kind() == .Name && p_tok_kind(p_tok + 1) == .Op && p_tok_text(p_tok + 1) == "." {
		return pm_dotted()
	}
	p_fail(pos, "mapping pattern keys may only match literals and attribute lookups")
}

pm_literal_test :: proc(pos: u32, subj: u32) -> Pm_Pat {
	lit, singleton := pm_literal()
	op: Op = .Is if singleton else .Eq
	return Pm_Pat{test = pm_cmp(pos, pm_name(pos, subj), op, lit)}
}

// ---------------------------------------------------------------------------
// Patterns
// ---------------------------------------------------------------------------

// Is the pattern that starts at the current token a sequence (an open `a, b`, or the inside of a parenthesis after the `(`)?
pm_is_sequence :: proc(top: bool) -> bool {
	if p_is_op("*") {
		return true
	}
	depth := 0
	k := p_tok
	for {
		kind := p_tok_kind(k)
		if kind == .Newline || kind == .Endmarker {
			return false
		}
		text := p_tok_text(k)
		if kind == .Op {
			switch text {
			case "(", "[", "{":
				depth += 1
			case ")", "]", "}":
				if depth == 0 {
					return false
				}
				depth -= 1
			case ",":
				if depth == 0 {
					return true
				}
			case ":":
				if top && depth == 0 {
					return false
				}
			}
		} else if kind == .Name && top && depth == 0 && text == "if" {
			return false
		}
		k += 1
	}
}

// The elements of a sequence pattern up to `close` (or, for an open sequence, up to the `:` or `if` that ends the pattern).
pm_elems :: proc(close: string, names: ^[dynamic]u32) -> []Pm_Elem {
	elems := make([dynamic]Pm_Elem, 0, 4, context.temp_allocator)
	for {
		if close != "" && p_is_op(close) {
			break
		}
		if close == "" && (p_is_op(":") || p_is_kw(.If)) {
			break
		}
		if p_is_op("*") {
			spos := p_pos()
			p_advance()
			id := p_mangle_name(p_expect_ident())
			e := Pm_Elem{star = true}
			if intern_get(id) != "_" {
				pm_add_name(names, id, spos)
				e.pat = Pm_Pat{kind = .Capture, name = id}
			}
			append(&elems, e)
		} else {
			h := p_hidden_id()
			append(&elems, Pm_Elem{subj = h, pat = pm_pattern(h, names)})
		}
		if !p_is_op(",") {
			break
		}
		p_advance()
	}
	return elems[:]
}

pm_sequence :: proc(pos: u32, subj: u32, elems: []Pm_Elem) -> Pm_Pat {
	n := len(elems)
	star := -1
	for e, i in elems {
		if e.star {
			if star >= 0 {
				p_fail(pos, "multiple starred names in sequence pattern")
			}
			star = i
		}
	}
	test := pm_or(pos, pm_isinstance(pos, subj, "list"), pm_isinstance(pos, subj, "tuple"))
	length := pm_call(pos, "len", pm_name(pos, subj))
	if star >= 0 {
		test = pm_and(pos, test, pm_cmp(pos, length, .Ge, p_int_node(pos, i64(n - 1))))
	} else {
		test = pm_and(pos, test, pm_cmp(pos, length, .Eq, p_int_node(pos, i64(n))))
	}
	for e, i in elems {
		if e.star {
			if e.pat.kind == .Capture {
				after := n - 1 - i
				upper: u32
				if after > 0 {
					upper = node_add(Node{kind = .Binary, op = .Sub, pos = pos, a = pm_call(pos, "len", pm_name(pos, subj)), b = p_int_node(pos, i64(after))})
				}
				slice_node := p_mk(.Slice, pos, p_int_node(pos, i64(i)), upper)
				piece := pm_call(pos, "list", p_mk(.Subscript, pos, pm_name(pos, subj), slice_node))
				test = pm_and(pos, test, pm_bind(pos, e.pat.name, piece))
			}
			continue
		}
		idx := i
		if star >= 0 && i > star {
			idx = i - n
		}
		value := p_mk(.Subscript, pos, pm_name(pos, subj), p_int_node(pos, i64(idx)))
		test = pm_and(pos, test, pm_sub(pos, e.pat, e.subj, value))
	}
	return Pm_Pat{test = test}
}

pm_paren :: proc(pos: u32, subj: u32, names: ^[dynamic]u32) -> Pm_Pat {
	p_advance() // (
	if p_is_op(")") {
		p_advance()
		return pm_sequence(pos, subj, nil)
	}
	if !pm_is_sequence(false) {
		pat := pm_pattern(subj, names)
		if !p_is_op(")") {
			p_unexpected()
		}
		p_advance()
		return pat
	}
	elems := pm_elems(")", names)
	if !p_is_op(")") {
		p_unexpected()
	}
	p_advance()
	return pm_sequence(pos, subj, elems)
}

pm_bracket :: proc(pos: u32, subj: u32, names: ^[dynamic]u32) -> Pm_Pat {
	p_advance() // [
	elems := pm_elems("]", names)
	if !p_is_op("]") {
		p_unexpected()
	}
	p_advance()
	return pm_sequence(pos, subj, elems)
}

pm_mapping :: proc(pos: u32, subj: u32, names: ^[dynamic]u32) -> Pm_Pat {
	p_advance() // {
	test := pm_isinstance(pos, subj, "dict")
	for !p_is_op("}") {
		kpos := p_pos()
		if p_is_op("**") {
			p_fail(kpos, "'**rest' in a mapping pattern is not supported")
		}
		start := p_tok
		key_in := pm_key()
		stop := p_tok
		p_tok = start
		key_get := pm_key()
		p_tok = stop
		if !p_is_op(":") {
			p_unexpected()
		}
		p_advance()
		h := p_hidden_id()
		pat := pm_pattern(h, names)
		test = pm_and(pos, test, pm_cmp(pos, key_in, .In, pm_name(pos, subj)))
		test = pm_and(pos, test, pm_sub(pos, pat, h, p_mk(.Subscript, pos, pm_name(pos, subj), key_get)))
		if !p_is_op(",") {
			break
		}
		p_advance()
	}
	if !p_is_op("}") {
		p_unexpected()
	}
	p_advance()
	return Pm_Pat{test = test}
}


// `C(` was seen: the class pattern with the current token on the `(`.
pm_class :: proc(pos: u32, subj: u32, cls: u32, names: ^[dynamic]u32) -> Pm_Pat {
	is_name := nodes[cls].kind == .Name
	builtin := is_name && pm_is_builtin_class(nodes[cls].a)
	Pm_Pos_Pat :: struct { apos: u32, h: u32, pat: Pm_Pat }
	Pm_Kw_Pat  :: struct { apos: u32, kw: u32, h: u32, pat: Pm_Pat }
	pos_pats := make([dynamic]Pm_Pos_Pat, 0, 4, context.temp_allocator)
	kw_pats  := make([dynamic]Pm_Kw_Pat, 0, 4, context.temp_allocator)
	p_advance() // (
	seen_kw := false
	for !p_is_op(")") {
		apos := p_pos()
		if p_kind() == .Name && p_tok_kind(p_tok + 1) == .Op && p_tok_text(p_tok + 1) == "=" {
			kw := p_expect_ident()
			p_advance() // =
			for prev in kw_pats {
				if prev.kw == kw {
					p_failf(apos, "attribute name repeated in class pattern: '%s'", intern_get(kw))
				}
			}
			seen_kw = true
			h := p_hidden_id()
			pat := pm_pattern(h, names)
			append(&kw_pats, Pm_Kw_Pat{apos = apos, kw = kw, h = h, pat = pat})
		} else {
			if seen_kw {
				p_fail(apos, "positional patterns follow keyword patterns")
			}
			if builtin {
				if len(pos_pats) >= 1 {
					p_failf(apos, "the class pattern of '%s' takes at most 1 positional sub-pattern", intern_get(nodes[cls].a))
				}
				pat := pm_pattern(subj, names)
				append(&pos_pats, Pm_Pos_Pat{apos = apos, h = subj, pat = pat})
			} else {
				h := p_hidden_id()
				pat := pm_pattern(h, names)
				append(&pos_pats, Pm_Pos_Pat{apos = apos, h = h, pat = pat})
			}
		}
		if !p_is_op(",") {
			break
		}
		p_advance()
	}
	if !p_is_op(")") {
		p_unexpected()
	}
	p_advance()
	test: u32
	if builtin || len(pos_pats) == 0 {
		test = pm_call(pos, "isinstance", pm_name(pos, subj), cls)
		for pp in pos_pats {
			test = pm_and(pp.apos, test, pp.pat.test)
		}
	} else {
		h_cls := p_hidden_id()
		h_ma := p_hidden_id()
		test = pm_and(pos, pm_bind(pos, h_cls, cls), pm_call(pos, "isinstance", pm_name(pos, subj), pm_name(pos, h_cls)))
		ma_call := pm_call(pos, "__canopy_match_args", pm_name(pos, h_cls), p_int_node(pos, i64(len(pos_pats))))
		test = pm_and(pos, test, pm_bind(pos, h_ma, ma_call))
		for pp, i in pos_pats {
			if i == 0 {
				an0a := p_mk(.Subscript, pp.apos, pm_name(pp.apos, h_ma), p_int_node(pp.apos, 0))
				an0b := p_mk(.Subscript, pp.apos, pm_name(pp.apos, h_ma), p_int_node(pp.apos, 0))
				is_self1 := pm_cmp(pp.apos, pm_name(pp.apos, h_ma), .Is, p_mk(.None_Lit, pp.apos))
				is_self2 := pm_cmp(pp.apos, pm_name(pp.apos, h_ma), .Is, p_mk(.None_Lit, pp.apos))
				has := p_mk(.If_Exp, pp.apos, is_self1, p_mk(.Bool_Lit, pp.apos, 1), pm_call(pp.apos, "hasattr", pm_name(pp.apos, subj), an0a))
				val := p_mk(.If_Exp, pp.apos, is_self2, pm_name(pp.apos, subj), pm_call(pp.apos, "getattr", pm_name(pp.apos, subj), an0b))
				test = pm_and(pp.apos, test, pm_and(pp.apos, has, pm_sub(pp.apos, pp.pat, pp.h, val)))
			} else {
				ania := p_mk(.Subscript, pp.apos, pm_name(pp.apos, h_ma), p_int_node(pp.apos, i64(i)))
				anib := p_mk(.Subscript, pp.apos, pm_name(pp.apos, h_ma), p_int_node(pp.apos, i64(i)))
				has := pm_call(pp.apos, "hasattr", pm_name(pp.apos, subj), ania)
				val := pm_call(pp.apos, "getattr", pm_name(pp.apos, subj), anib)
				test = pm_and(pp.apos, test, pm_and(pp.apos, has, pm_sub(pp.apos, pp.pat, pp.h, val)))
			}
		}
	}
	for kp in kw_pats {
		has := pm_call(kp.apos, "hasattr", pm_name(kp.apos, subj), p_mk(.Str_Lit, kp.apos, kp.kw))
		val := p_mk(.Attribute, kp.apos, pm_name(kp.apos, subj), kp.kw)
		test = pm_and(kp.apos, test, pm_and(kp.apos, has, pm_sub(kp.apos, kp.pat, kp.h, val)))
	}
	return Pm_Pat{test = test}
}

// A NAME at the current token: a wildcard, a capture, a value pattern a.b.C or a class pattern C(...) / a.b.C(...).
pm_name_pattern :: proc(pos: u32, subj: u32, names: ^[dynamic]u32) -> Pm_Pat {
	nt := p_tok_text(p_tok + 1)
	if p_tok_kind(p_tok + 1) == .Op && (nt == "." || nt == "(") {
		cls := pm_dotted()
		if !p_is_op("(") {
			return Pm_Pat{test = pm_cmp(pos, pm_name(pos, subj), .Eq, cls)}
		}
		return pm_class(pos, subj, cls, names)
	}
	id := p_mangle_name(p_expect_ident())
	if intern_get(id) == "_" {
		return Pm_Pat{kind = .Wild}
	}
	pm_add_name(names, id, pos)
	return Pm_Pat{test = pm_bind(pos, id, pm_name(pos, subj)), kind = .Capture, name = id}
}

pm_closed :: proc(subj: u32, names: ^[dynamic]u32) -> Pm_Pat {
	pos := p_pos()
	#partial switch p_kind() {
	case .Number, .String:
		return pm_literal_test(pos, subj)
	case .Op:
		switch p_text() {
		case "-":
			return pm_literal_test(pos, subj)
		case "(":
			return pm_paren(pos, subj, names)
		case "[":
			return pm_bracket(pos, subj, names)
		case "{":
			return pm_mapping(pos, subj, names)
		}
	case .Name:
		#partial switch p_cur_kw() {
		case .None, .True, .False:
			return pm_literal_test(pos, subj)
		case .Empty:
			return pm_name_pattern(pos, subj, names)
		}
	}
	p_unexpected()
}

pm_unreachable :: proc(pos: u32, pat: Pm_Pat) -> ! {
	if pat.kind == .Wild {
		p_fail(pos, "wildcard makes remaining patterns unreachable")
	}
	p_failf(pos, "name capture '%s' makes remaining patterns unreachable", intern_get(pat.name))
}

// closed ('|' closed)*: every alternative binds the same names.
pm_or_pattern :: proc(subj: u32, names: ^[dynamic]u32) -> Pm_Pat {
	pos := p_pos()
	first_names := make([dynamic]u32, 0, 4, context.temp_allocator)
	pat := pm_closed(subj, &first_names)
	for p_is_op("|") {
		if pat.kind != .Other {
			pm_unreachable(pos, pat)
		}
		p_advance()
		alt_names := make([dynamic]u32, 0, 4, context.temp_allocator)
		alt := pm_closed(subj, &alt_names)
		same := len(alt_names) == len(first_names)
		if same {
			for n in alt_names {
				found := false
				for m in first_names {
					found = found || m == n
				}
				same = same && found
			}
		}
		if !same {
			p_fail(pos, "alternative patterns bind different names")
		}
		pat = Pm_Pat{test = pm_or(pos, pat.test, alt.test), kind = .Other}
	}
	for n in first_names {
		pm_add_name(names, n, pos)
	}
	return pat
}

// or_pattern ['as' NAME]
pm_pattern :: proc(subj: u32, names: ^[dynamic]u32) -> Pm_Pat {
	pos := p_pos()
	pat := pm_or_pattern(subj, names)
	if !p_is_kw(.As) {
		return pat
	}
	p_advance()
	npos := p_pos()
	id := p_mangle_name(p_expect_ident())
	if intern_get(id) == "_" {
		p_fail(npos, "cannot use '_' as a target")
	}
	pm_add_name(names, id, npos)
	bind := pm_bind(pos, id, pm_name(pos, subj))
	if pat.kind == .Wild {
		return Pm_Pat{test = bind, kind = .Capture, name = id}
	}
	return Pm_Pat{test = pm_and(pos, pat.test, bind)}
}

// The pattern of a `case`: a pattern, or an open sequence `a, *b, c`.
pm_case_pattern :: proc(subj: u32, names: ^[dynamic]u32) -> Pm_Pat {
	pos := p_pos()
	if !pm_is_sequence(true) {
		return pm_pattern(subj, names)
	}
	return pm_sequence(pos, subj, pm_elems("", names))
}

// ---------------------------------------------------------------------------
// The statement
// ---------------------------------------------------------------------------

// The current token is the `match` of a match statement (p_is_match_stmt): appends the statements it becomes to out.
p_parse_match :: proc(out: ^[dynamic]u32) {
	Clause :: struct {
		pos, cond, body: u32,
		cname:           u32, // an irrefutable clause that captures: the name
		irref:           bool, // no test (a wildcard or a capture without a guard): only the last clause can be one
	}
	pos := p_pos()
	p_advance() // match
	subject := p_parse_named(false)
	if p_is_op(",") {
		items := make([dynamic]u32, 0, 4, context.temp_allocator)
		append(&items, subject)
		for p_is_op(",") {
			p_advance()
			if p_is_op(":") {
				break
			}
			append(&items, p_parse_named(false))
		}
		subject = p_mk(.Tuple_Display, nodes[subject].pos, list_add(items[:]))
	}
	if !p_is_op(":") {
		p_fail(p_pos(), "expected ':'")
	}
	p_advance()
	if p_kind() != .Newline {
		p_unexpected()
	}
	p_advance()
	if p_kind() != .Indent {
		line, _ := line_col(pos)
		p_failf(p_pos(), "expected an indented block after 'match' statement on line %d", line)
	}
	p_advance()
	subj := p_hidden_id()
	clauses := make([dynamic]Clause, 0, 4, context.temp_allocator)
	unreachable_pos: u32
	unreachable_pat: Pm_Pat
	p_depth += 1
	for p_kind() == .Name && p_text() == "case" {
		cpos := p_pos()
		if unreachable_pos != 0 {
			pm_unreachable(unreachable_pos, unreachable_pat)
		}
		p_advance()
		ppos := p_pos()
		names := make([dynamic]u32, 0, 4, context.temp_allocator)
		pat := pm_case_pattern(subj, &names)
		guard: u32
		if p_is_kw(.If) {
			p_advance()
			guard = p_parse_named(false)
		}
		if pat.kind != .Other && guard == 0 {
			unreachable_pos = ppos
			unreachable_pat = pat
		}
		body := p_parse_suite("'case' statement", cpos)
		cond := pm_and(cpos, pat.test, guard)
		if cond == 0 {
			cond = p_mk(.Bool_Lit, cpos, 1)
		}
		append(&clauses, Clause{cpos, cond, body, pat.name, pat.kind != .Other && guard == 0})
	}
	p_depth -= 1
	if len(clauses) == 0 {
		p_unexpected()
	}
	if p_kind() == .Dedent {
		p_advance()
	} else if p_kind() != .Endmarker {
		p_unexpected()
	}
	append(out, p_assign_node(pos, p_mk(.Name, pos, subj), subject))
	else_ref: u32
	count := len(clauses)
	last := clauses[count - 1]
	if last.irref {
		// the last clause matches whatever is left: its body is the else branch (a capture becomes an assignment)
		stmts := make([dynamic]u32, 0, 8, context.temp_allocator)
		if last.cname != 0 {
			append(&stmts, p_assign_node(last.pos, p_mk(.Name, last.pos, last.cname), p_mk(.Name, last.pos, subj)))
		}
		append(&stmts, ..list_get(last.body))
		count -= 1
		if count == 0 {
			append(out, ..stmts[:])
			return
		}
		else_ref = list_add(stmts[:])
	}
	for i := count - 1; i > 0; i -= 1 {
		c := clauses[i]
		n := p_mk(.If, c.pos, c.cond, c.body, else_ref)
		else_ref = list_add([]u32{n})
	}
	c := clauses[0]
	append(out, p_mk(.If, c.pos, c.cond, c.body, else_ref))
}
