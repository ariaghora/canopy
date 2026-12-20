package main

// ===========================================================================================================
// Parser output contract (milestone 2)
//
// The parser produces the flat AST of docs/DESIGN.md "AST" plus the node kinds appended to `Node_Kind` in
// src/common.odin. Fields not mentioned are 0 after parsing (the checker fills `type`, symbol ids, ...).
// `pos` is the byte offset of the node's first token unless stated. "list ref" = index into `extra` (0 = empty list).
// "interned" = id from `intern`. The parser never reports a type problem: it only rejects syntax that milestone 2
// does not support (messages are listed in the hand-over of the parser round and in the comments below).
//
// Changed meaning of existing kinds
//   Call        a = callee: ANY expression node (Name, Attribute for `o.m(x)`, Call for `f(x)(y)`, Subscript, ...);
//               b = list ref of positional argument nodes; c = list ref of 2m words `name, value` (keyword arguments,
//               interned name + node, kept as in milestone 1; the checker rejects them where unsupported). pos = pos of callee.
//               A generator expression that is the ONLY argument (`sum(x for x in y)`) is one `Gen_Exp` node in b.
//   Assign      a = first target; b = value; c = list ref of further targets (chained `a = b = v`). Every target is a Name,
//               an Attribute or a Subscript (a Subscript whose index is a Slice node is a slice target: the checker rejects it).
//               The value b may be an unparenthesised tuple (`x = 1, 2` is a Tuple_Display).
//   Ann_Assign  a = target: a Name (annotated attribute/subscript targets are rejected by the parser);
//               b = annotation: ANY expression node (`int`, `None`, `list[int]` = Subscript, `Optional[int]`,
//               `Union[int, str]` = Subscript with a Tuple_Display index, `"str"` = Str_Lit, ...); c = value or 0.
//   Aug_Assign  op as before; a = target: a Name, an Attribute or a Subscript; b = value.
//   For         a = target: a Name (tuple targets are rejected); b = iterable: ANY expression (a Tuple_Display for
//               `for x in 1, 2:`); c = body list ref.
//   Return      a = value or 0; may be a Tuple_Display (`return a, b`).
//   Expr_Stmt   a = any expression (docstrings are Str_Lit expression statements; `1, 2` is a Tuple_Display).
//   Func_Def    a = name; b = list ref of 3n words `name, annotation word, symbol id` per parameter (as in milestone 1).
//               The annotation word is 0 (no annotation), an annotation expression node, or a `Param_Default` node
//               (the parameter has a default value). Use `param_split(word)` (common.odin) -> (annotation, default).
//               A parameter with no annotation is NOT a parser error. c = body list ref; d = return annotation (ANY
//               expression, 0 if missing); e = symbol id (checker). Inside a `Class_Def` body a Func_Def is a method.
//               The parser rejects non-default parameters after a default one.
//   Name        unchanged (a = interned name).
//
// New expression kinds
//   List_Display   a = list ref of element nodes. `[]` has a = 0. pos = '['.
//   Tuple_Display  a = list ref of element nodes. `()` has a = 0, `(1,)` one element. pos = '(' for a parenthesised tuple,
//                  the first element for an unparenthesised one (`x = 1, 2`, `return a, b`, `for i in 1, 2`, `d[1, 2]`).
//                  A parenthesised expression without a comma is NOT a tuple: it yields the inner node itself.
//   Dict_Display   a = list ref of 2n words `key, value, key, value, ...` in source order. `{}` has a = 0. pos = '{'.
//   Subscript      a = object; b = index: an expression, a `Slice`, or a Tuple_Display (`d[1, 2]`; a Tuple_Display index
//                  containing a Slice is rejected by the parser). pos = pos of the object.
//   Slice          a = lower, b = upper, c = step; each 0 when absent. `x[:]` has all three 0. Only appears as the
//                  index (b) of a Subscript. pos = first token of the slice.
//   Attribute      a = object; b = interned attribute name (never a keyword; dunder names such as `__name__`,
//                  `__class__`, `__dict__` are accepted here, the checker decides); c = 0 (checker). pos = pos of the object.
//   Lambda         a = list ref of 3n words `name, word, symbol id` per parameter (word: 0 or a `Param_Default` node with a = 0;
//                  parameters have no annotations); b = body expression; c = symbol id of the anonymous function (checker).
//   List_Comp      a = element expression; b = list ref of `Comp_For` nodes, outermost clause first. pos = '['.
//   Gen_Exp        same layout as List_Comp. pos = '(' (parenthesised) or the element (sole call argument).
//   Comp_For       one `for ... in ... [if ...]*` clause: a = target (a Name; tuple targets are rejected by the parser);
//                  b = iterable expression (an `or`-level expression: no conditional expression, no lambda);
//                  c = list ref of condition expressions (each `if` of the clause, in order; 0 if none);
//                  d = symbol id of the loop variable (checker). pos = 'for'.
//   Param_Default  only inside a parameter list (see Func_Def): a = annotation node or 0, b = default expression. Never a
//                  statement or expression operand.
//   Ellipsis_Lit   `...`. The parser accepts it ONLY as a whole item of a subscript (`tuple[int, ...]`, `x[...]`); anywhere
//                  else `...` is rejected ("'...' (Ellipsis) is not supported"). The checker accepts it only inside an
//                  annotation (as the second argument of `tuple[X, ...]`) and rejects every other use.
//
// New statement kinds
//   Class_Def      a = interned class name; b = body list ref: statements (Func_Def methods, Pass, Expr_Stmt of a Str_Lit
//                  and any other statement the statement parser accepts, e.g. Assign: the checker rejects what it does not
//                  support); c = class id (checker). Bases or keywords in `class C(...)` are rejected by the parser
//                  ('inheritance is not supported'); `class C():` is accepted as no bases. Only at module level.
//   Del            a = list ref of target nodes: each a Name, a Subscript or an Attribute (`del (a, b)` is flattened).
//   Import         `import a.b as c, d`: a = list ref of 2n words `module, alias`: interned dotted module name, interned
//                  alias or 0. The parser accepts `import` in any block: the checker decides (module level only, M2.4).
//   Import_From    `from m import x as y, z`: a = interned module name (0 for `from . import x`); b = number of leading
//                  dots (relative level); c = list ref of 2n words `name, alias` (alias 0 when absent); d = 1 for
//                  `from m import *` (then c = 0).
//
// Precedence (tightest first): atom; trailers `.name`, `(args)`, `[index]` left to right; `**`; unary `- + ~`;
// `* / // %`; `+ -`; `<< >>`; `&`; `^`; `|`; comparisons (incl. `in`, `not in`, `is`, `is not`); `not`; `and`; `or`;
// `a if c else b`; `lambda`. `-x[0]` is Unary(Subscript); `x[i] ** 2` is Binary(Subscript, 2); `not x in y` is Not(Compare).
// Comprehensions and generator expressions only inside brackets; `lambda` and the conditional expression are
// expressions (a Tuple_Display needs a comma at statement/subscript/return/for-iterable level only).
//
// Still rejected by the parser with a message naming the construct: `x[1:2, 3]`, nested classes, type parameters, `type`
// statements, `async`/`await`/`yield`, `with` (whatever the other groups of docs/STDLIB_SURVEY.md have not taken yet).
// The earlier entries of this list (walrus, `while`/`for ... else`, `@`, `del name`, slice assignment, `match`) are accepted now:
// see src/walrus.odin, src/delname.odin, src/slices.odin, src/match.odin and the loop-else desugaring of p_finish_loop.
// ===========================================================================================================

import "core:fmt"

import "core:math"

import "core:strconv"

import "core:strings"

// Triple-quoted strings (milestone 3). The decoder below handles them like CPython (newlines kept,
// CRLF becomes LF; checked against `ast.literal_eval`).
P_ALLOW_TRIPLE_QUOTED :: true



// Expressions whose tree is deeper than this are rejected: unary chains, `**` chains, conditional-expression
// chains, trailer chains (`.name`, `(...)`, `[...]`; a method call `.m()` is two trailers) and long
// left-associative chains such as `a + b + c + ...` all count. The checker and emitter recurse over the tree, and
// main raises the stack limit (raise_stack_limit) so this many levels fit. The emitter keeps the generated C
// flat for every chain form (`not`, comparisons, `and`/`or`, `if`/`else`), because clang stops at 2048 nested
// brackets. CPython accepts about 61000 terms of `a + b + ...`; between this bound and that one canopy gives a
// compile error, never a wrong binary. Nested parentheses and brackets stop earlier, at CPython's own limit of
// 200 (the lexer). Why 8000 and not 10000: GCC 14 -O2 inside a 2 GB container compiles a 9250-term `v and v and ...`
// chain of tagged values in a function, and is killed on 9500 terms; 8000 leaves a margin.
P_MAX_NESTING :: 8000

// Parser state. The parser is single threaded and runs once.
@(thread_local) p_tok:     int // index of the current token

@(thread_local) p_depth:   int // nesting of indented blocks, 0 at module level

@(thread_local) p_in_func: bool // inside a def body

@(thread_local) p_in_class: bool // inside the body of a class (classes exist at module level only)

@(thread_local) p_cur_class: u32 // interned name of the class whose body is being parsed (0 outside a class)

@(thread_local) p_mangle_prefix: string // "_ClassName" (leading '_' stripped) for private name mangling inside a class, "" otherwise
@(thread_local) p_future_annotations: bool // true after `from __future__ import annotations` in the current file (PEP 563)
@(thread_local) p_ann_text: map[u32]u32 // annotation node -> interned source text when p_future_annotations is true

@(thread_local) p_used_super: bool // a zero-argument super() was parsed in the class body being parsed (Class_Def.f = 1: the class is a hierarchy class)

@(thread_local) p_cur_self: u32 // interned name of the first parameter of the method being parsed (0 outside a method)
@(thread_local) p_cls_fn_depth: int // nesting depth of def/lambda scopes inside the current class (0 in class body, 1 in direct method, >=2 in nested closure)

@(thread_local) p_loops:   int // nesting of loops inside the current def (or module level)

@(thread_local) p_gen: bool // the def being parsed holds a yield (it becomes a generator function, Node_Flag.Generator)
@(thread_local) p_gen_nested: bool // the def being parsed holds a parenthesised yield, `f(a) + (yield)`: values computed before it must survive it (gen_nested)

@(thread_local) p_nest:    int // expression nesting, bounded by P_MAX_NESTING

// ---------------------------------------------------------------------------
// Token access. Past the end of the array every token reads as ENDMARKER.
// ---------------------------------------------------------------------------

p_tok_kind :: proc(i: int) -> Token_Kind {
	if i >= len(tokens) {
		return .Endmarker
	}
	return tokens.kind[i]
}

p_tok_pos :: proc(i: int) -> u32 {
	if i >= len(tokens) {
		return u32(len(source))
	}
	return tokens.start[i]
}

p_tok_text :: proc(i: int) -> string {
	if i >= len(tokens) {
		return ""
	}
	return token_text(i)
}

p_kind :: proc() -> Token_Kind {
	return p_tok_kind(p_tok)
}

p_pos :: proc() -> u32 {
	return p_tok_pos(p_tok)
}

p_text :: proc() -> string {
	return p_tok_text(p_tok)
}

p_advance :: proc() {
	if p_tok < len(tokens) {
		p_tok += 1
	}
}

p_is_op :: proc(s: string) -> bool {
	return p_kind() == .Op && p_text() == s
}

p_is_kw :: proc(id: Name_Id) -> bool {
	return p_kind() == .Name && p_text() == NAME_TEXT[id]
}

// The keyword at the current token, or .Empty when it is not a keyword.
p_cur_kw :: proc() -> Name_Id {
	if p_kind() != .Name {
		return .Empty
	}
	id, found := intern_map[p_text()]
	if found && id >= u32(Name_Id.False) && id <= u32(Name_Id.Yield) {
		return Name_Id(id)
	}
	return .Empty
}

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------

p_fail :: proc(pos: u32, msg: string) -> ! {
	fatal(pos, "%s", msg)
}

p_failf :: proc(pos: u32, format: string, args: ..any) -> ! {
	fatal(pos, "%s", fmt.tprintf(format, ..args))
}

p_unexpected :: proc() -> ! {
	pos := p_pos()
	#partial switch p_kind() {
	case .Indent:
		p_fail(pos, "unexpected indent")
	case .Op:
		switch p_text() {
		case "...":
			p_fail(pos, "'...' (Ellipsis) is not supported")
		}
	}
	p_fail(pos, "invalid syntax")
}

p_enter :: proc() {
	p_nest += 1
	if p_nest > P_MAX_NESTING {
		p_fail(p_pos(), "expression is nested too deeply")
	}
}

p_mk :: proc(kind: Node_Kind, pos: u32, a: u32 = 0, b: u32 = 0, c: u32 = 0) -> u32 {
	return node_add(Node{kind = kind, pos = pos, a = a, b = b, c = c})
}

// ---------------------------------------------------------------------------
// Identifiers
// ---------------------------------------------------------------------------

// Interned id of the Name token i. Rejects non-ASCII names and the banned eval/exec/compile.
p_name_id :: proc(i: int) -> u32 {
	text := token_text(i)
	for k in 0 ..< len(text) {
		if text[k] >= 0x80 {
			p_fail(p_tok_pos(i), "non-ASCII identifiers are not supported")
		}
	}
	id := intern(text)
	if strings.has_prefix(text, "__canopy_d") {
		p_failf(p_tok_pos(i), "names that start with '__canopy_d' are reserved for the compiler")
	}

	return id
}

p_is_keyword_id :: proc(id: u32) -> bool {
	return id >= u32(Name_Id.False) && id <= u32(Name_Id.Yield)
}

// A plain identifier (not a keyword) as a definition name, parameter or similar.
p_expect_ident :: proc() -> u32 {
	if p_kind() != .Name {
		p_unexpected()
	}
	id := p_name_id(p_tok)
	if p_is_keyword_id(id) {
		p_unexpected()
	}
	p_advance()
	return id
}

// Compute the private-name mangling prefix ("_" + class name with leading "_" stripped) for a class, or "" if all "_".
p_class_mangle_prefix :: proc(name: u32) -> string {
	s := intern_get(name)
	for len(s) > 0 && s[0] == '_' {
		s = s[1:]
	}
	if len(s) == 0 {
		return ""
	}
	return intern_get(intern(strings.concatenate({"_", s}, context.temp_allocator)))
}

// Python private name mangling inside a class: `__foo` (at least 2 leading '_', at most 1 trailing '_') -> `_Class__foo`.
p_mangle_name :: proc(id: u32) -> u32 {
	if p_mangle_prefix == "" {
		return id
	}
	s := intern_get(id)
	if len(s) < 3 || s[0] != '_' || s[1] != '_' {
		return id
	}
	if s[len(s) - 1] == '_' && s[len(s) - 2] == '_' {
		return id
	}
	if strings.has_prefix(s, "__canopy_") || strings.has_prefix(s, "__genexpr_") {
		return id
	}
	return intern(strings.concatenate({p_mangle_prefix, s}, context.temp_allocator))
}

// ---------------------------------------------------------------------------
// Literals
// ---------------------------------------------------------------------------

p_digit_val :: proc(c: u8) -> int {
	switch c {
	case '0' ..= '9':
		return int(c - '0')
	case 'a' ..= 'f':
		return int(c - 'a') + 10
	case 'A' ..= 'F':
		return int(c - 'A') + 10
	}
	return -1
}

p_is_prefixed_int :: proc(text: string) -> bool {
	if len(text) > 1 && text[0] == '0' {
		switch text[1] {
		case 'x', 'X', 'o', 'O', 'b', 'B':
			return true
		}
	}
	return false
}

p_is_float_text :: proc(text: string) -> bool {
	if p_is_prefixed_int(text) {
		return false
	}
	for k in 0 ..< len(text) {
		switch text[k] {
		case '.', 'e', 'E':
			return true
		}
	}
	return false
}

p_is_imag_text :: proc(text: string) -> bool {
	return len(text) > 0 && (text[len(text) - 1] == 'j' || text[len(text) - 1] == 'J')
}

// Value of an integer literal token; ok is false when it does not fit in 64 bits unsigned.
p_decode_int :: proc(text: string) -> (value: u64, ok: bool) {
	base := u128(10)
	s := text
	if p_is_prefixed_int(text) {
		switch text[1] {
		case 'x', 'X':
			base = 16
		case 'o', 'O':
			base = 8
		case:
			base = 2
		}
		s = text[2:]
	}
	acc: u128
	for k in 0 ..< len(s) {
		if s[k] == '_' {
			continue
		}
		d := p_digit_val(s[k])
		if d < 0 || u128(d) >= base {
			return 0, false
		}
		acc = acc * base + u128(d)
		if acc > u128(max(u64)) {
			return 0, false
		}
	}
	return u64(acc), true
}

// An integer literal beyond int64 (hex, octal and binary literals are converted to decimal text here). A decimal literal of more than 4300
// digits is a compile error, as in CPython (the digit limit applies to int(str) and to source literals, not to hex literals).
p_big_lit :: proc(pos: u32, text: string, neg: bool) -> u32 {
	base := 10
	s := text
	prefixed := p_is_prefixed_int(text)
	if prefixed {
		switch text[1] {
		case 'x', 'X':
			base = 16
		case 'o', 'O':
			base = 8
		case:
			base = 2
		}
		s = text[2:]
	}
	dec := make([dynamic]u8, 0, len(s) + 8, context.temp_allocator) // decimal digits, least significant first
	append(&dec, 0)
	for k in 0 ..< len(s) {
		if s[k] == '_' {
			continue
		}
		d := p_digit_val(s[k])
		if d < 0 || d >= base {
			p_fail(pos, "invalid integer literal")
		}
		carry := d
		for j in 0 ..< len(dec) {
			x := int(dec[j]) * base + carry
			dec[j] = u8(x % 10)
			carry = x / 10
		}
		for carry > 0 {
			append(&dec, u8(carry % 10))
			carry /= 10
		}
	}
	if !prefixed && len(dec) > 4300 {
		p_failf(pos, "Exceeds the limit (4300 digits) for integer string conversion: value has %d digits; use sys.set_int_max_str_digits() to increase the limit - Consider hexadecimal for huge integer literals to avoid decimal conversion limits.", len(dec))
	}
	sb: strings.Builder
	strings.builder_init(&sb, context.temp_allocator)
	if neg {
		strings.write_byte(&sb, '-')
	}
	for j := len(dec) - 1; j >= 0; j -= 1 {
		strings.write_byte(&sb, '0' + dec[j])
	}
	n := Node {
		kind  = .Int_Lit,
		pos   = pos,
		flags = {.Big_Lit},
		c     = intern(strings.to_string(sb)),
	}
	node_set_bits(&n, (u64(1) << 63) if neg else u64(max(i64)))
	return node_add(n)
}

p_int_lit :: proc(pos: u32, bits: u64) -> u32 {
	n := Node {
		kind = .Int_Lit,
		pos  = pos,
	}
	node_set_bits(&n, bits)
	return node_add(n)
}

p_parse_number :: proc() -> u32 {
	pos := p_pos()
	text := p_text()
	p_advance()
	if p_is_imag_text(text) {
		b := strings.builder_make(context.temp_allocator)
		for k in 0 ..< len(text) - 1 {
			if text[k] != '_' {
				strings.write_byte(&b, text[k])
			}
		}
		v, ok := strconv.parse_f64(strings.to_string(b))
		if math.is_inf(v) {
			p_fail(pos, "imaginary literal is too large: it overflows to infinity")
		}
		if !ok {
			p_fail(pos, "invalid imaginary literal")
		}
		n := Node {
			kind  = .Float_Lit,
			flags = {.Imag_Lit},
			pos   = pos,
		}
		node_set_bits(&n, transmute(u64)v)
		return node_add(n)
	}
	if p_is_float_text(text) {
		b := strings.builder_make(context.temp_allocator)
		for k in 0 ..< len(text) {
			if text[k] != '_' {
				strings.write_byte(&b, text[k])
			}
		}
		v, ok := strconv.parse_f64(strings.to_string(b))
		if math.is_inf(v) { 	// out of range: strconv reports ok = false and +Inf
			p_fail(pos, "float literal is too large: it overflows to infinity")
		}
		if !ok {
			p_fail(pos, "invalid float literal")
		}
		n := Node {
			kind = .Float_Lit,
			pos  = pos,
		}
		node_set_bits(&n, transmute(u64)v)
		return node_add(n)
	}
	v, ok := p_decode_int(text)
	if !ok || v > u64(max(i64)) {
		return p_big_lit(pos, text, false)
	}
	return p_int_lit(pos, v)
}

// `\xhh`, `\uhhhh`, `\Uhhhhhhhh` starting at body[i] (just after the letter). Returns the new index.
p_hex_escape :: proc(b: ^strings.Builder, body: string, i: int, digits: int, letter: u8, epos: u32) -> int {
	if i + digits > len(body) {
		p_failf(epos, "(unicode error) truncated \\%cXX escape", letter)
	}
	v: u32
	for k in 0 ..< digits {
		d := p_digit_val(body[i + k])
		if d < 0 {
			p_failf(epos, "(unicode error) truncated \\%cXX escape", letter)
		}
		v = v << 4 | u32(d)
	}
	if v > 0x10ffff {
		p_failf(
			epos,
			"unicode escape '\\%c%s' is out of range: it denotes a code point above U+10FFFF (illegal Unicode character)",
			letter,
			body[i:i + digits],
		)
	}
	if v >= 0xd800 && v <= 0xdfff {
		strings.write_byte(b, u8(0xE0 | (v >> 12)))
		strings.write_byte(b, u8(0x80 | ((v >> 6) & 0x3F)))
		strings.write_byte(b, u8(0x80 | (v & 0x3F)))
		return i + digits
	}
	strings.write_rune(b, rune(v))
	return i + digits
}

// Appends the decoded value of the String token `tok` to b.
p_decode_string :: proc(tok: int, b: ^strings.Builder) -> bool {
	text := token_text(tok)
	pos := p_tok_pos(tok)
	raw := false
	j := 0
	is_bytes := false
	for j < len(text) && text[j] != '\'' && text[j] != '"' {
		switch text[j] {
		case 'r', 'R':
			raw = true
		case 'b', 'B':
			is_bytes = true
		case 'f', 'F':
			p_fail(pos, "f-strings are not supported yet")
		}
		j += 1
	}
	if j >= len(text) {
		p_fail(pos, "invalid syntax")
	}
	q := text[j]
	body_start := j + 1
	body_end := len(text) - 1
	if len(text) - j >= 6 && text[j + 1] == q && text[j + 2] == q {
		if !P_ALLOW_TRIPLE_QUOTED {
			p_fail(pos, "triple-quoted string literals are not supported (only single-line strings)")
		}
		body_start = j + 3
		body_end = len(text) - 3
	}
	if body_end < body_start {
		p_fail(pos, "invalid syntax")
	}
	body := text[body_start:body_end]
	base := pos + u32(body_start)
	if is_bytes {
		p_decode_bytes_body(b, body, base, raw)
		return true
	}
	p_decode_body(b, body, base, raw)
	return false
}

// Decode an escape sequence shared by str and bytes literals (line continuation, single-char escapes, octal).
// Returns (next_index, handled). For octal escapes, bytes mode writes a masked byte while str mode writes a rune.
p_decode_common_escape :: proc(b: ^strings.Builder, body: string, i: int, e: byte, as_bytes: bool) -> (int, bool) {
	switch e {
	case '\n':
		// backslash-newline: the line continues
		return i, true
	case '\r':
		if i < len(body) && body[i] == '\n' {
			return i + 1, true
		}
		return i, true
	case '\\', '\'', '"':
		strings.write_byte(b, e)
		return i, true
	case 'a':
		strings.write_byte(b, 7)
		return i, true
	case 'b':
		strings.write_byte(b, 8)
		return i, true
	case 'f':
		strings.write_byte(b, 12)
		return i, true
	case 'n':
		strings.write_byte(b, 10)
		return i, true
	case 'r':
		strings.write_byte(b, 13)
		return i, true
	case 't':
		strings.write_byte(b, 9)
		return i, true
	case 'v':
		strings.write_byte(b, 11)
		return i, true
	case '0' ..= '7':
		v := int(e - '0')
		ni := i
		for k := 0; k < 2 && ni < len(body) && body[ni] >= '0' && body[ni] <= '7'; k += 1 {
			v = v * 8 + int(body[ni] - '0')
			ni += 1
		}
		if as_bytes {
			strings.write_byte(b, u8(v & 0xff))
		} else {
			strings.write_rune(b, rune(v))
		}
		return ni, true
	}
	return i, false
}

// The bytes of a bytes-literal body appended to b (p_decode_body for bytes): only ASCII characters may be written in the literal, \xhh is one
// byte, \ooo an octal byte (modulo 256), and \u, \U and \N are not escapes (the backslash stays), as in CPython.
p_decode_bytes_body :: proc(b: ^strings.Builder, body: string, base: u32, raw: bool) {
	i := 0
	for i < len(body) {
		c := body[i]
		if c >= 0x80 {
			p_fail(base + u32(i), "bytes can only contain ASCII literal characters")
		}
		if c == '\r' { 	// CRLF and a lone CR are newlines: they read as LF
			strings.write_byte(b, '\n')
			i += 1
			if i < len(body) && body[i] == '\n' {
				i += 1
			}
			continue
		}
		if c != '\\' || raw {
			strings.write_byte(b, c)
			i += 1
			continue
		}
		epos := base + u32(i)
		i += 1
		if i >= len(body) {
			p_fail(epos, "invalid syntax")
		}
		e := body[i]
		i += 1
		if ni, handled := p_decode_common_escape(b, body, i, e, true); handled {
			i = ni
			continue
		}
		if e == 'x' {
			if i + 2 > len(body) || p_digit_val(body[i]) < 0 || p_digit_val(body[i + 1]) < 0 {
				p_failf(epos, "(value error) invalid \\x escape at position %d", int(epos - base))
			}
			strings.write_byte(b, u8(p_digit_val(body[i]) << 4 | p_digit_val(body[i + 1])))
			i += 2
		} else {
			// an unknown escape keeps its backslash, the next character is copied normally
			strings.write_byte(b, '\\')
			i -= 1
		}
	}
}

// The escapes and newlines of `body` (the text between the quotes, or a piece of it) appended to b; base is the source offset of
// body[0] (error positions).
p_decode_body :: proc(b: ^strings.Builder, body: string, base: u32, raw: bool) {
	i := 0
	for i < len(body) {
		c := body[i]
		if c == '\r' { 	// CRLF and a lone CR are newlines: they read as LF
			strings.write_byte(b, '\n')
			i += 1
			if i < len(body) && body[i] == '\n' {
				i += 1
			}
			continue
		}
		if c != '\\' || raw {
			strings.write_byte(b, c)
			i += 1
			continue
		}
		epos := base + u32(i)
		i += 1
		if i >= len(body) {
			p_fail(epos, "invalid syntax")
		}
		e := body[i]
		i += 1
		if ni, handled := p_decode_common_escape(b, body, i, e, false); handled {
			i = ni
			continue
		}
		switch e {
		case 'x':
			i = p_hex_escape(b, body, i, 2, 'x', epos)
		case 'u':
			i = p_hex_escape(b, body, i, 4, 'u', epos)
		case 'U':
			i = p_hex_escape(b, body, i, 8, 'U', epos)
		case 'N':
			if i >= len(body) || body[i] != '{' {
				p_fail(epos, "(unicode error) 'unicodeescape' codec can't decode bytes: malformed \\N character escape")
			}
			i += 1
			nstart := i
			for i < len(body) && body[i] != '}' && body[i] != '\n' && body[i] != '\r' {
				i += 1
			}
			if i >= len(body) || body[i] != '}' || i == nstart {
				p_fail(epos, "(unicode error) 'unicodeescape' codec can't decode bytes: malformed \\N character escape")
			}
			uname := body[nstart:i]
			i += 1
			if !unicode_name_write(b, uname) {
				p_failf(epos, "(unicode error) 'unicodeescape' codec can't decode bytes: unknown Unicode character name '%s'", uname)
			}
		case:
			// an unknown escape keeps its backslash, the next character is copied normally
			strings.write_byte(b, '\\')
			i -= 1
		}
	}
}

// One or more adjacent string literals.
p_parse_strings :: proc() -> u32 {
	pos := p_pos()
	ps := fs_new_parts()
	has_f := false
	has_t := false
	n_bytes := 0
	n_text := 0
	for p_kind() == .String {
		if fs_is_tstring(p_tok) {
			has_t = true
			ts_token(p_tok, &ps)
		} else if fs_is_fstring(p_tok) {
			has_f = true
			n_text += 1
			fs_token(p_tok, &ps)
		} else {
			if p_decode_string(p_tok, &ps.lit) {
				n_bytes += 1
			} else {
				n_text += 1
			}
		}
		p_advance()
	}
	if has_t && (n_bytes > 0 || n_text > 0) {
		p_fail(pos, "cannot mix t-string literals with string or bytes literals")
	}
	if n_bytes > 0 && n_text > 0 {
		p_fail(pos, "cannot mix bytes and nonbytes literals")
	}
	if has_t {
		return ts_join(&ps, pos)
	}
	if !has_f {
		if n_bytes > 0 {
			lit := p_mk(.Str_Lit, pos, intern(strings.to_string(ps.lit)))
			return p_mk(.Call, pos, p_mk(.Name, pos, intern("__canopy_bytes")), list_add([]u32{lit}))
		}
		return p_mk(.Str_Lit, pos, intern(strings.to_string(ps.lit)))
	}
	return fs_join(&ps, pos)
}

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

p_parse_expr :: proc() -> u32 {
	p_enter()
	defer p_nest -= 1
	start := p_pos()
	if p_is_kw(.Lambda) {
		return p_parse_lambda()
	}
	body := p_parse_or()
	if p_is_kw(.If) {
		p_advance()
		cond := p_parse_or()
		if !p_is_kw(.Else) {
			p_fail(p_pos(), "expected 'else' after 'if' expression")
		}
		p_advance()
		other := p_parse_expr()
		return p_mk(.If_Exp, start, cond, body, other)
	}
	return body
}

// lambda [parameters] ':' expression. The parameters are names with optional default values (no annotations).
p_parse_lambda :: proc() -> u32 {
	pos := p_pos()
	p_advance()
	params := p_parse_params(true)
	if !p_is_op(":") {
		p_unexpected()
	}
	p_advance()
	p_in_lambda += 1
	saved_self := p_cur_self
	saved_cls_fn := p_cls_fn_depth
	if p_cur_class != 0 {
		p_cls_fn_depth += 1
		p_cur_self = 0
		if len(list_get(params)) > 0 {
			p_cur_self = list_get(params)[0]
		}
	}
	saved_gen := p_gen
	saved_nested := p_gen_nested
	saved_async := p_in_async
	saved_comp_depth := p_comp_await_depth
	saved_bad_pos := p_bad_await_pos
	saved_bad_comp := p_bad_await_is_comp
	saved_aw_cnt := p_await_count
	p_gen = false
	p_gen_nested = false
	p_in_async = false
	p_comp_await_depth = 0
	p_bad_await_pos = 0
	p_bad_await_is_comp = false
	hoist_before := p_lambda_hoists
	body := p_parse_expr()
	is_gen := p_gen
	is_nested := p_gen_nested
	p_gen = saved_gen
	p_gen_nested = saved_nested
	p_in_async = saved_async
	p_comp_await_depth = saved_comp_depth
	p_bad_await_pos = saved_bad_pos
	p_bad_await_is_comp = saved_bad_comp
	p_await_count = saved_aw_cnt
	p_cur_self = saved_self
	p_cls_fn_depth = saved_cls_fn
	p_in_lambda -= 1
	inner_defs := p_unhoist_lambdas(hoist_before, -1, -1)
	if is_gen || len(inner_defs) > 0 {
		// `lambda: (yield)` or a lambda whose body contains a hoisted generator expression becomes a def (as CPython compiles it)
		// that goes before the statement, and the expression names it; the closure conversion sees an ordinary nested def.
		name := intern(fmt.tprintf("__canopy_lamgen%d", p_hoist_count))
		p_hoist_count += 1
		if deco_base == nil {
			deco_base = make(map[u32]string)
			deco_owner = make(map[u32]string)
		}
		deco_base[name] = "<lambda>"
		stmts := make([dynamic]u32, 0, len(inner_defs) + 1, context.temp_allocator)
		append(&stmts, ..inner_defs[:])
		append(&stmts, p_mk(.Return, pos, body))
		flags: Node_Flags = {.Generator} if is_gen else {}
		if is_nested {
			flags += {.Gen_Nested}
		}
		fn := node_add(Node{kind = .Func_Def, pos = pos, a = name, b = params, c = list_add(stmts[:]), flags = flags})
		if is_nested {
			gen_nested[name] = true
		}
		append(&p_hoisted, fn)
		p_lambda_hoists += 1
		p_lambda_hoist_pos = pos
		p_lambda_hoist_what = 1
		append(&p_lam_hoist_list, Lam_Hoist{stmt = fn})
		return p_mk(.Name, pos, name)
	}
	return node_add(Node{kind = .Lambda, pos = pos, a = params, b = body})
}

p_parse_params :: proc(is_lambda: bool) -> u32 {
	close := ":" if is_lambda else ")"
	params := make([dynamic]u32, 0, 12, context.temp_allocator)
	// `*args` and `**kwargs` are kept apart and go last in the list: positional, keyword-only, *args, **kwargs (callbind.odin, PF_*)
	var_args: [3]u32
	var_kw: [3]u32
	has_slash := false
	seen_default := false
	kwonly := false
	for !p_is_op(close) {
		if var_kw[0] != 0 {
			p_fail(p_pos(), "arguments cannot follow var-keyword argument")
		}
		if p_is_op("*") && !kwonly && p_tok_kind(p_tok + 1) == .Op && (p_tok_text(p_tok + 1) == "," || p_tok_text(p_tok + 1) == close) {
			// a bare `*`: the parameters that follow are keyword-only
			spos := p_pos()
			p_advance()
			if !p_is_op(",") {
				p_fail(spos, "named parameters must follow bare *")
			}
			p_advance()
			if p_is_op(close) || p_is_op("**") {
				p_fail(spos, "named parameters must follow bare *")
			}
			kwonly = true
			continue
		}
		if p_is_op("*") || p_is_op("**") {
			is_kw := p_is_op("**")
			spos := p_pos()
			if !is_kw && kwonly {
				p_fail(spos, "* argument may appear only once")
			}
			p_advance()
			npos := p_pos()
			name := p_mangle_name(p_expect_ident())
			for k := 0; k < len(params); k += 3 {
				if params[k] == name {
					p_failf(npos, "duplicate argument '%s' in function definition", intern_get(name))
				}
			}
			if var_args[0] == name {
				p_failf(npos, "duplicate argument '%s' in function definition", intern_get(name))
			}
			if !is_lambda && p_is_op(":") {
				p_advance()
				_ = p_parse_annotation() // the annotation of the elements: not needed, the parameter is a tuple / dict of Values
			}
			if p_is_op("=") {
				p_fail(p_pos(), "var-keyword argument cannot have default value" if is_kw else "var-positional argument cannot have default value")
			}
			// the parameter is annotated with the type of the collection it receives, so every pass treats it like any annotated parameter
			ann := p_mk(.Name, npos, intern("dict" if is_kw else "tuple"))
			word := p_mk(.Param_Default, npos, ann, 0, 4 if is_kw else 2)
			if is_kw {
				var_kw = {name, word, 0}
			} else {
				var_args = {name, word, 0}
				kwonly = true
			}
			if p_is_op(",") {
				p_advance()
				continue
			}
			break
		}
		if p_is_op("/") {
			spos := p_pos()
			if len(params) == 0 {
				p_fail(spos, "at least one argument must precede /")
			}
			if has_slash {
				p_fail(spos, "/ may appear only once")
			}
			if kwonly {
				p_fail(spos, "/ must be ahead of *")
			}
			has_slash = true
			p_advance()
			for k := 0; k < len(params); k += 3 {
				pann, pdef := param_split(params[k + 1])
				params[k + 1] = p_mk(.Param_Default, spos, pann, pdef, 8)
			}
			if p_is_op(",") {
				p_advance()
				continue
			}
			break
		}
		ppos := p_pos()
		pname := p_mangle_name(p_expect_ident())
		for k := 0; k < len(params); k += 3 {
			if params[k] == pname {
				p_failf(ppos, "duplicate argument '%s' in function definition", intern_get(pname))
			}
		}
		if var_args[0] == pname {
			p_failf(ppos, "duplicate argument '%s' in function definition", intern_get(pname))
		}
		word: u32
		if !is_lambda && p_is_op(":") {
			p_advance()
			word = p_parse_annotation()
		}
		if p_is_op("=") {
			p_advance()
			dpos := p_pos()
			dflt := p_parse_expr()
			if !p_default_is_const(dflt) {
				dflt = p_hoist_default(is_lambda, word, dflt, dpos)
			}
			word = p_mk(.Param_Default, ppos, word, dflt, 1 if kwonly else 0)
			if !kwonly {
				seen_default = true
			}
		} else if kwonly {
			word = p_mk(.Param_Default, ppos, word, 0, 1)
		} else if seen_default {
			p_fail(ppos, "parameter without a default follows parameter with a default")
		}
		append(&params, pname, word, 0)
		if p_is_op(",") {
			p_advance()
		} else {
			break
		}
	}
	if var_args[0] != 0 {
		append(&params, var_args[0], var_args[1], var_args[2])
	}
	if var_kw[0] != 0 {
		append(&params, var_kw[0], var_kw[1], var_kw[2])
	}
	return list_add(params[:])
}

// expression list at statement level: `e` or `e, e, ...` (an unparenthesised tuple becomes a Tuple_Display).
p_parse_exprs :: proc() -> u32 {
	start := p_pos()
	first := p_parse_item()
	if !p_is_op(",") {
		return first
	}
	items := make([dynamic]u32, 0, 4, context.temp_allocator)
	append(&items, first)
	for p_is_op(",") {
		p_advance()
		if p_at_exprs_end() {
			break
		}
		append(&items, p_parse_item())
	}
	return p_mk(.Tuple_Display, start, list_add(items[:]))
}

// True where an unparenthesised expression list ends after a trailing comma.
p_at_exprs_end :: proc() -> bool {
	if p_kind() == .Newline || p_kind() == .Endmarker {
		return true
	}
	if p_kind() == .Op {
		switch p_text() {
		case ";", "=", ":", ")", "]", "}":
			return true
		}
	}
	return false
}

p_parse_or :: proc() -> u32 {
	start := p_pos()
	left := p_parse_and()
	base := p_nest
	defer p_nest = base
	for p_is_kw(.Or) {
		p_enter()
		p_advance()
		right := p_parse_and()
		left = node_add(Node{kind = .Bool_Op, op = .Or, pos = start, a = left, b = right})
	}
	return left
}

p_parse_and :: proc() -> u32 {
	start := p_pos()
	left := p_parse_not()
	base := p_nest
	defer p_nest = base
	for p_is_kw(.And) {
		p_enter()
		p_advance()
		right := p_parse_not()
		left = node_add(Node{kind = .Bool_Op, op = .And, pos = start, a = left, b = right})
	}
	return left
}

p_parse_not :: proc() -> u32 {
	if p_is_kw(.Not) {
		p_enter()
		defer p_nest -= 1
		start := p_pos()
		p_advance()
		operand := p_parse_not()
		return node_add(Node{kind = .Unary, op = .Not, pos = start, a = operand})
	}
	return p_parse_comparison()
}

// The comparison operator at the current token and the number of tokens it takes (0: none here).
// `in`, `not in`, `is`, `is not` are parsed; the checker decides which uses are accepted.
p_compare_op :: proc() -> (op: Op, ntok: int) {
	#partial switch p_kind() {
	case .Op:
		switch p_text() {
		case "==":
			return .Eq, 1
		case "!=":
			return .Ne, 1
		case "<":
			return .Lt, 1
		case "<=":
			return .Le, 1
		case ">":
			return .Gt, 1
		case ">=":
			return .Ge, 1
		}
	case .Name:
		next_is_name := p_tok_kind(p_tok + 1) == .Name
		if p_is_kw(.Is) {
			if next_is_name && p_tok_text(p_tok + 1) == "not" {
				return .Is_Not, 2
			}
			return .Is, 1
		}
		if p_is_kw(.In) {
			return .In, 1
		}
		if p_is_kw(.Not) && next_is_name && p_tok_text(p_tok + 1) == "in" {
			return .Not_In, 2
		}
	}
	return .None, 0
}

p_parse_comparison :: proc() -> u32 {
	start := p_pos()
	left := p_parse_bitor()
	op, ntok := p_compare_op()
	if ntok == 0 {
		return left
	}
	items := make([dynamic]u32, 0, 8, context.temp_allocator)
	for ntok > 0 {
		for _ in 0 ..< ntok {
			p_advance()
		}
		rhs := p_parse_bitor()
		append(&items, u32(op), rhs)
		op, ntok = p_compare_op()
	}
	return p_mk(.Compare, start, left, list_add(items[:]))
}

// bitwise or: bit_xor ('|' bit_xor)*. `@` (matrix multiplication) is rejected here, where an operator may follow.
p_parse_bitor :: proc() -> u32 {
	start := p_pos()
	left := p_parse_bitxor()
	base := p_nest
	defer p_nest = base
	for p_is_op("|") {
		p_enter()
		p_advance()
		right := p_parse_bitxor()
		left = node_add(Node{kind = .Binary, op = .Bit_Or, pos = start, a = left, b = right})
	}
	if p_is_op("@") {
		p_failf(p_pos(), "operator '%s' is not supported yet", p_text())
	}
	return left
}

p_parse_bitxor :: proc() -> u32 {
	start := p_pos()
	left := p_parse_bitand()
	base := p_nest
	defer p_nest = base
	for p_is_op("^") {
		p_enter()
		p_advance()
		right := p_parse_bitand()
		left = node_add(Node{kind = .Binary, op = .Bit_Xor, pos = start, a = left, b = right})
	}
	return left
}

p_parse_bitand :: proc() -> u32 {
	start := p_pos()
	left := p_parse_shift()
	base := p_nest
	defer p_nest = base
	for p_is_op("&") {
		p_enter()
		p_advance()
		right := p_parse_shift()
		left = node_add(Node{kind = .Binary, op = .Bit_And, pos = start, a = left, b = right})
	}
	return left
}

// shift: sum (('<<' | '>>') sum)*  (looser than + and -, tighter than & | ^ and comparisons, left associative)
p_parse_shift :: proc() -> u32 {
	start := p_pos()
	left := p_parse_sum()
	base := p_nest
	defer p_nest = base
	for p_is_op("<<") || p_is_op(">>") {
		p_enter()
		op := Op.Shl if p_text() == "<<" else Op.Shr
		p_advance()
		right := p_parse_sum()
		left = node_add(Node{kind = .Binary, op = op, pos = start, a = left, b = right})
	}
	return left
}

p_parse_sum :: proc() -> u32 {
	start := p_pos()
	left := p_parse_term()
	base := p_nest
	defer p_nest = base
	for p_is_op("+") || p_is_op("-") {
		p_enter()
		op := Op.Add if p_text() == "+" else Op.Sub
		p_advance()
		right := p_parse_term()
		left = node_add(Node{kind = .Binary, op = op, pos = start, a = left, b = right})
	}
	return left
}

p_parse_term :: proc() -> u32 {
	start := p_pos()
	left := p_parse_factor()
	base := p_nest
	defer p_nest = base
	for p_kind() == .Op {
		op: Op
		switch p_text() {
		case "*":
			op = .Mul
		case "/":
			op = .Div
		case "//":
			op = .Floor_Div
		case "%":
			op = .Mod
		case "@":
			op = .Mat_Mul
		case:
			return left
		}
		p_enter()
		p_advance()
		right := p_parse_factor()
		left = node_add(Node{kind = .Binary, op = op, pos = start, a = left, b = right})
	}
	return left
}

// factor: unary + - (looser than `**` on its left operand: -2 ** 2 is -(2 ** 2))
p_parse_factor :: proc() -> u32 {
	if p_kind() == .Op {
		start := p_pos()
		switch p_text() {
		case "-", "+":
			p_enter()
			defer p_nest -= 1
			neg := p_text() == "-"
			p_advance()
			// `-<int literal>` is one negative literal (so -9223372036854775808 works),
			// unless the literal is the base of a power: -2 ** 2 is -(2 ** 2).
			if neg && p_kind() == .Number {
				text := p_text()
				next_is_pow := p_tok_kind(p_tok + 1) == .Op && (p_tok_text(p_tok + 1) == "**" || p_tok_text(p_tok + 1) == "[" || p_tok_text(p_tok + 1) == "(" || p_tok_text(p_tok + 1) == ".")
				if !next_is_pow && !p_is_float_text(text) && !p_is_imag_text(text) {
					v, ok := p_decode_int(text)
					if !ok || v > u64(max(i64)) + 1 {
						p_advance()
						return p_big_lit(start, text, true)
					}
					p_advance()
					return p_int_lit(start, 0 - v)
				}
			}
			operand := p_parse_factor()
			return node_add(Node{kind = .Unary, op = .Neg if neg else .Pos, pos = start, a = operand})
		case "~":
			p_enter()
			defer p_nest -= 1
			p_advance()
			operand := p_parse_factor()
			return node_add(Node{kind = .Unary, op = .Invert, pos = start, a = operand})
		}
	}
	return p_parse_power()
}

// power: primary ['**' factor]  (right associative; the exponent may carry a unary minus)
p_parse_power :: proc() -> u32 {
	start := p_pos()
	base: u32
	if p_is_kw(.Await) {
		p_note_await(start, false)
		p_advance()
		base = cv_call(start, "__canopy_await", p_parse_primary())
	} else {
		base = p_parse_primary()
	}
	if p_is_op("**") {
		p_advance()
		exponent := p_parse_factor()
		return node_add(Node{kind = .Binary, op = .Pow, pos = start, a = base, b = exponent})
	}
	return base
}

// atom followed by trailers: `.name`, `(arguments)`, `[index]`, left to right
p_parse_primary :: proc() -> u32 {
	start := p_pos()
	node := p_parse_atom()
	base := p_nest
	defer p_nest = base
	for {
		if p_is_op("(") {
			p_enter()
			is_super := nodes[node].kind == .Name && intern_get(nodes[node].a) == "super"
			node = p_parse_call(node, start)
			if is_super {
				node = p_make_super(node, start)
			}
		} else if p_is_op(".") {
			p_enter()
			p_advance()
			if p_kind() != .Name {
				p_unexpected()
			}
			id := p_name_id(p_tok)
			if p_is_keyword_id(id) {
				p_unexpected()
			}
			p_advance()
			node = node_add(Node{kind = .Attribute, pos = start, a = node, b = p_mangle_name(id)})
		} else if p_is_op("[") {
			p_enter()
			node = p_parse_subscript(node, start)
		} else {
			break
		}
	}
	return node
}

// `[` index `]` after an object: one expression or slice, or a comma list (a Tuple_Display whose items may be slices).
p_parse_subscript :: proc(obj: u32, start: u32) -> u32 {
	p_advance() // [
	items := make([dynamic]u32, 0, 4, context.temp_allocator)
	first_pos := p_pos()
	comma := false
	for {
		if p_is_op("]") {
			if len(items) == 0 {
				p_unexpected()
			}
			break
		}
		append(&items, p_parse_slice_item())
		if p_is_op(",") {
			comma = true
			p_advance()
		} else {
			break
		}
	}
	if !p_is_op("]") {
		p_unexpected()
	}
	p_advance()
	index: u32
	if len(items) == 1 && !comma {
		index = items[0]
	} else {
		index = p_mk(.Tuple_Display, first_pos, list_add(items[:]))
	}
	return p_mk(.Subscript, start, obj, index)
}

// One element of a subscript: an expression or `[lower]:[upper][:[step]]` (a Slice node).
p_parse_slice_item :: proc() -> u32 {
	pos := p_pos()
	if p_is_op("...") {
		p_advance()
		if !p_is_op(",") && !p_is_op("]") {
			p_fail(pos, "'...' (Ellipsis) is not supported")
		}
		return p_mk(.Ellipsis_Lit, pos)
	}
	lower: u32
	if !p_is_op(":") {
		lower = p_parse_expr()
		if !p_is_op(":") {
			return lower
		}
	}
	p_advance() // :
	upper, step: u32
	if !p_is_op(":") && !p_is_op("]") && !p_is_op(",") {
		upper = p_parse_expr()
	}
	if p_is_op(":") {
		p_advance()
		if !p_is_op("]") && !p_is_op(",") {
			step = p_parse_expr()
		}
	}
	return p_mk(.Slice, pos, lower, upper, step)
}

p_parse_call :: proc(callee: u32, start: u32) -> u32 {
	p_advance() // (
	args := make([dynamic]u32, 0, 8, context.temp_allocator)
	kws := make([dynamic]u32, 0, 8, context.temp_allocator)
	if p_is_fused_consumer(callee) {
		p_fused_at = p_tok
	}
	for !p_is_op(")") {
		if p_is_op("*") || p_is_op("**") {
			// `*xs` is a Starred node among the positional arguments (also after a keyword: CPython evaluates every positional
			// operand before the keyword values); `**d` is the keyword pair (0, d).
			is_dstar := p_is_op("**")
			spos := p_pos()
			p_advance()
			value := p_parse_expr()
			if is_dstar {
				append(&kws, 0, value)
			} else {
				for k := 0; k < len(kws); k += 2 {
					if kws[k] == 0 {
						p_fail(spos, "iterable argument unpacking follows keyword argument unpacking")
					}
				}
				append(&args, p_mk(.Starred, spos, value))
			}
			if p_is_op(",") {
				p_advance()
				continue
			}
			break
		}
		if p_kind() == .Name && p_tok_kind(p_tok + 1) == .Op && p_tok_text(p_tok + 1) == "=" {
			kpos := p_pos()
			name := p_name_id(p_tok)
			if p_is_keyword_id(name) {
				p_fail(kpos, "invalid syntax")
			}
			for k := 0; k < len(kws); k += 2 {
				if kws[k] == name {
					p_failf(kpos, "keyword argument repeated: %s", intern_get(name))
				}
			}
			p_advance()
			p_advance()
			value := p_parse_expr()
			append(&kws, name, value)
		} else {
			if len(kws) > 0 {
				p_fail(p_pos(), "positional argument follows keyword argument")
			}
			apos := p_pos()
			lam0 := p_lambda_hoists
			use_head := len(args) == 0
			head: Comp_Head_Save
			if use_head {
				head = p_comp_head_enter()
			}
			arg := p_parse_named(false)
			if p_is_kw(.For) || p_is_kw(.Async) {
				// a generator expression is only allowed as the sole argument: `f(x for x in y)`
				if len(args) > 0 {
					p_fail(apos, "Generator expression must be parenthesized")
				}
				clauses, inner_defs, is_async, iter0_awaits := p_parse_comp_clauses(lam0, &head)
				p_comp_await_depth = head.depth
				p_bad_await_pos = head.bad_pos
				p_bad_await_is_comp = head.bad_is_comp
				p_await_count = head.await_cnt + iter0_awaits
				if is_async {
					arg = p_genexp_value(apos, arg, clauses, inner_defs[:], true)
				} else if p_is_fused_consumer(callee) && len(inner_defs) == 0 && iter0_awaits == 0 {
					arg = node_add(Node{kind = .Gen_Exp, pos = apos, a = arg, b = clauses})
				} else {
					arg = p_genexp_value(apos, arg, clauses, inner_defs[:])
				}
				if !p_is_op(")") {
					p_fail(apos, "Generator expression must be parenthesized")
				}
			} else if use_head {
				p_comp_head_leave_not_comp(head)
			}
			append(&args, arg)
		}
		if p_is_op(",") {
			p_advance()
		} else {
			break
		}
	}
	if !p_is_op(")") {
		p_unexpected()
	}
	p_advance()
	return p_mk(.Call, start, callee, list_add(args[:]), list_add(kws[:]))
}

// Comprehension targets must be plain names (also inside a tuple pattern).
p_check_comp_target :: proc(e: u32) {
	n := nodes[e]
	#partial switch n.kind {
	case .Name:
	case .Starred:
		p_check_comp_target(n.a)
	case .Tuple_Display, .List_Display:
		for el in list_get(n.a) {
			p_check_comp_target(el)
		}
	case:
		p_fail(n.pos, "comprehension targets must be plain names")
	}
}

// `for a, (b, c) in it` in a comprehension is expanded into ordinary single-name clauses, each over a one-element list:
//   for h in it  for u in [__canopy_unpack(h, 2, -1)]  for a in [u[0]]  for h2 in [u[1]]  for u2 in [__canopy_unpack(h2, 2, -1)]  for b in [u2[0]]  for c in [u2[1]]
// so the count check (ValueError) runs when the element is bound, before the conditions and the later clauses, as in CPython.
p_comp_pattern :: proc(target: u32, src: u32, clauses: ^[dynamic]u32) {
	t := nodes[target]
	elems := list_get(t.a)
	star := -1
	for e, i in elems {
		if nodes[e].kind == .Starred {
			star = i
		}
	}
	u := p_hidden_id()
	args := make([dynamic]u32, 0, 3, context.temp_allocator)
	append(&args, p_mk(.Name, t.pos, src), p_int_node(t.pos, i64(len(elems))), p_int_node(t.pos, i64(star)))
	call := p_mk(.Call, t.pos, p_mk(.Name, t.pos, intern("__canopy_unpack")), list_add(args[:]))
	append(clauses, p_mk(.Comp_For, t.pos, p_mk(.Name, t.pos, u), p_mk(.List_Display, t.pos, list_add([]u32{call})), 0))
	for e, i in elems {
		inner := e
		if i == star {
			inner = nodes[e].a
		}
		pos := nodes[e].pos
		item := p_mk(.Subscript, pos, p_mk(.Name, pos, u), p_int_node(pos, i64(i)))
		one := p_mk(.List_Display, pos, list_add([]u32{item}))
		if p_is_target_seq(inner) {
			h := p_hidden_id()
			append(clauses, p_mk(.Comp_For, pos, p_mk(.Name, pos, h), one, 0))
			p_comp_pattern(inner, h, clauses)
		} else {
			append(clauses, p_mk(.Comp_For, pos, inner, one, 0))
		}
	}
}

// One or more `[async] for target in iterable [if cond]*` clauses (the current token is `for` or `async`): a list ref of Comp_For nodes.
p_parse_comp_clauses :: proc(lam0: int, head: ^Comp_Head_Save) -> (u32, [dynamic]u32, bool, int) {
	clauses := make([dynamic]u32, 0, 4, context.temp_allocator)
	iter0_start := -1
	iter0_end := -1
	has_async_for := false
	iter0_awaits := 0
	for p_is_kw(.For) || p_is_kw(.Async) {
		is_async_clause := false
		fpos := p_pos()
		if p_is_kw(.Async) {
			is_async_clause = true
			has_async_for = true
			p_advance()
			if !p_is_kw(.For) {
				p_fail(p_pos(), "expected 'for' after 'async'")
			}
		}
		p_advance()
		tpos := p_pos()
		target := p_parse_for_target()
		seq := p_is_target_seq(target)
		if seq {
			p_check_target(target)
			p_check_comp_target(target)
		} else if nodes[target].kind != .Name {
			p_fail(tpos, "the target of a for loop must be a plain name")
		}
		if !p_is_kw(.In) {
			p_fail(p_pos(), "expected 'in'")
		}
		p_advance()
		is_first := len(clauses) == 0
		if is_first {
			iter0_start = p_lambda_hoists
		}
		iter: u32
		if is_first {
			// The outermost iterable runs in the enclosing scope, not inside this comprehension's body.
			my_bad_pos := p_bad_await_pos
			my_bad_comp := p_bad_await_is_comp
			p_comp_await_depth = head.depth
			p_bad_await_pos = head.bad_pos
			p_bad_await_is_comp = head.bad_is_comp
			aw_before := p_await_count
			iter = p_parse_or()
			iter0_awaits = p_await_count - aw_before
			head.bad_pos = p_bad_await_pos
			head.bad_is_comp = p_bad_await_is_comp
			p_comp_await_depth = head.depth + 1
			p_bad_await_pos = my_bad_pos
			p_bad_await_is_comp = my_bad_comp
			iter0_end = p_lambda_hoists
		} else {
			iter = p_parse_or()
		}
		if have_walrus && cv_lc_has(iter, .Walrus) {
			p_fail(nodes[iter].pos, "assignment expression cannot be used in a comprehension iterable expression")
		}
		conds := make([dynamic]u32, 0, 2, context.temp_allocator)
		for p_is_kw(.If) {
			p_advance()
			append(&conds, p_parse_or())
		}
		if seq {
			h := p_hidden_id()
			outer_cf := p_mk(.Comp_For, fpos, p_mk(.Name, tpos, h), iter, 0)
			if is_async_clause {
				nodes[outer_cf].flags += {.Async_For}
			}
			append(&clauses, outer_cf)
			p_comp_pattern(target, h, &clauses)
			if len(conds) > 0 {
				nodes[clauses[len(clauses) - 1]].c = list_add(conds[:])
			}
			continue
		}
		cf := p_mk(.Comp_For, fpos, target, iter, list_add(conds[:]))
		if is_async_clause {
			nodes[cf].flags += {.Async_For}
		}
		append(&clauses, cf)
	}
	inner_defs: [dynamic]u32
	if p_lambda_hoists != lam0 {
		inner_defs = p_unhoist_lambdas(lam0, iter0_start, iter0_end)
	}
	body_has_await := (p_await_count - head.await_cnt - iter0_awaits) > 0
	return list_add(clauses[:]), inner_defs, has_async_for || body_has_await, iter0_awaits
}

p_parse_atom :: proc() -> u32 {
	pos := p_pos()
	#partial switch p_kind() {
	case .Name:
		id := p_name_id(p_tok)
		if p_is_keyword_id(id) {
			#partial switch Name_Id(id) {
			case .True:
				p_advance()
				return p_mk(.Bool_Lit, pos, 1)
			case .False:
				p_advance()
				return p_mk(.Bool_Lit, pos, 0)
			case .None:
				p_advance()
				return p_mk(.None_Lit, pos)
			case .Yield:
				p_fail(pos, "'yield' needs parentheses here: write (yield ...)")
			case .Await, .Async:
				p_fail(pos, "invalid syntax")
			}
			p_unexpected()
		}
		p_advance()
		if p_cur_class != 0 && (p_in_func || p_in_lambda > 0) && intern_get(id) == "__class__" {
			p_used_super = true
			return p_mk(.Name, pos, p_cur_class)
		}
		return p_mk(.Name, pos, p_mangle_name(id))
	case .Number:
		return p_parse_number()
	case .String:
		return p_parse_strings()
	case .Op:
		switch p_text() {
		case "(":
			return p_parse_paren(pos)
		case "[":
			return p_parse_list_display(pos)
		case "{":
			return p_parse_brace(pos)
		case "*", "**":
			p_fail(pos, "starred expressions are not supported")
		case "...":
			p_advance()
			return p_mk(.Name, pos, intern("Ellipsis"))
		}
	}
	p_unexpected()
}

// `(` ... `)`: unit tuple `()`, a generator expression, a tuple `(a,)` / `(a, b)`, or a parenthesised expression
// (which yields the inner node itself).
p_parse_paren :: proc(pos: u32) -> u32 {
	at := p_tok
	p_advance() // (
	if p_is_op(")") {
		p_advance()
		return p_mk(.Tuple_Display, pos)
	}
	if p_is_kw(.Yield) {
		y := p_parse_yield()
		p_gen_nested = true
		if !p_is_op(")") {
			p_unexpected()
		}
		p_advance()
		return y
	}
	lam0 := p_lambda_hoists
	head := p_comp_head_enter()
	first := p_parse_named(true)
	if p_is_kw(.For) || p_is_kw(.Async) {
		clauses, inner_defs, is_async, iter0_awaits := p_parse_comp_clauses(lam0, &head)
		p_comp_await_depth = head.depth
		p_bad_await_pos = head.bad_pos
		p_bad_await_is_comp = head.bad_is_comp
		p_await_count = head.await_cnt + iter0_awaits
		if !p_is_op(")") {
			p_unexpected()
		}
		p_advance()
		if is_async {
			return p_genexp_value(pos, first, clauses, inner_defs[:], true)
		}
		if at == p_fused_at && p_is_op(")") && len(inner_defs) == 0 && iter0_awaits == 0 {
			return p_mk(.Gen_Exp, pos, first, clauses)
		}
		return p_genexp_value(pos, first, clauses, inner_defs[:])
	}
	p_comp_head_leave_not_comp(head)
	if p_is_op(",") {
		items := make([dynamic]u32, 0, 4, context.temp_allocator)
		append(&items, first)
		for p_is_op(",") {
			p_advance()
			if p_is_op(")") {
				break
			}
			append(&items, p_parse_named(true))
		}
		if !p_is_op(")") {
			p_unexpected()
		}
		p_advance()
		return p_mk(.Tuple_Display, pos, list_add(items[:]))
	}
	if !p_is_op(")") {
		p_unexpected()
	}
	p_advance()
	return first
}

// `[` ... `]`: a list display or a list comprehension.
p_parse_list_display :: proc(pos: u32) -> u32 {
	p_advance() // [
	if p_is_op("]") {
		p_advance()
		return p_mk(.List_Display, pos)
	}
	lam0 := p_lambda_hoists
	head := p_comp_head_enter()
	first := p_parse_named(true)
	if p_is_kw(.For) || p_is_kw(.Async) {
		clauses, inner_defs, is_async, iter0_awaits := p_parse_comp_clauses(lam0, &head)
		p_comp_await_depth = head.depth
		p_bad_await_pos = head.bad_pos
		p_bad_await_is_comp = head.bad_is_comp
		p_await_count = head.await_cnt + iter0_awaits
		if !p_is_op("]") {
			p_unexpected()
		}
		p_advance()
		if is_async {
			p_note_await(pos, true)
			return p_comp_value(pos, first, clauses, 0, inner_defs[:], true)
		}
		if len(inner_defs) > 0 {
			return p_comp_value(pos, first, clauses, 0, inner_defs[:])
		}
		return p_mk(.List_Comp, pos, first, clauses)
	}
	p_comp_head_leave_not_comp(head)
	items := make([dynamic]u32, 0, 8, context.temp_allocator)
	append(&items, first)
	for p_is_op(",") {
		p_advance()
		if p_is_op("]") {
			break
		}
		append(&items, p_parse_named(true))
	}
	if !p_is_op("]") {
		p_unexpected()
	}
	p_advance()
	return p_mk(.List_Display, pos, list_add(items[:]))
}

// `{` ... `}`: a dict display, a set display, a dict comprehension or a set comprehension. `**m` in a dict display is the pair
// (a None_Lit node with c = 1, m): see is_dict_unpack_key. `*` unpacking in a set display is rejected.
// A set comprehension is a `List_Comp` with c = 1, a dict comprehension a `List_Comp` with c = 2 whose element is the
// Tuple_Display (key, value): every tree walker that knows List_Comp then handles them without a new case.
p_parse_brace :: proc(pos: u32) -> u32 {
	p_advance() // {
	if p_is_op("}") {
		p_advance()
		return p_mk(.Dict_Display, pos)
	}
	pairs := make([dynamic]u32, 0, 8, context.temp_allocator)
	if p_is_op("**") {
		p_parse_dict_unpack(&pairs)
		return p_parse_dict_rest(pos, &pairs)
	}
	if p_is_op("*") {
		items := make([dynamic]u32, 0, 8, context.temp_allocator)
		append(&items, p_parse_named(true))
		for p_is_op(",") {
			p_advance()
			if p_is_op("}") {
				break
			}
			append(&items, p_parse_named(true))
		}
		if !p_is_op("}") {
			p_unexpected()
		}
		p_advance()
		return p_mk(.Set_Display, pos, list_add(items[:]))
	}
	lam0 := p_lambda_hoists
	head := p_comp_head_enter()
	first := p_parse_expr()
	if !p_is_op(":") {
		if p_is_kw(.For) || p_is_kw(.Async) {
			clauses, inner_defs, is_async, iter0_awaits := p_parse_comp_clauses(lam0, &head)
			p_comp_await_depth = head.depth
			p_bad_await_pos = head.bad_pos
			p_bad_await_is_comp = head.bad_is_comp
			p_await_count = head.await_cnt + iter0_awaits
			if !p_is_op("}") {
				p_unexpected()
			}
			p_advance()
			if is_async {
				p_note_await(pos, true)
				return p_comp_value(pos, first, clauses, 1, inner_defs[:], true)
			}
			if len(inner_defs) > 0 {
				return p_comp_value(pos, first, clauses, 1, inner_defs[:])
			}
			return p_mk(.List_Comp, pos, first, clauses, 1)
		}
		p_comp_head_leave_not_comp(head)
		if p_is_op(",") || p_is_op("}") {
			items := make([dynamic]u32, 0, 8, context.temp_allocator)
			append(&items, first)
			for p_is_op(",") {
				p_advance()
				if p_is_op("}") {
					break
				}
				append(&items, p_parse_named(true))
			}
			if !p_is_op("}") {
				p_unexpected()
			}
			p_advance()
			return p_mk(.Set_Display, pos, list_add(items[:]))
		}
		p_unexpected()
	}
	p_advance()
	value := p_parse_expr()
	if p_is_kw(.For) || p_is_kw(.Async) {
		clauses, inner_defs, is_async, iter0_awaits := p_parse_comp_clauses(lam0, &head)
		p_comp_await_depth = head.depth
		p_bad_await_pos = head.bad_pos
		p_bad_await_is_comp = head.bad_is_comp
		p_await_count = head.await_cnt + iter0_awaits
		if !p_is_op("}") {
			p_unexpected()
		}
		p_advance()
		pair := p_mk(.Tuple_Display, nodes[first].pos, list_add([]u32{first, value}))
		if is_async {
			p_note_await(pos, true)
			return p_comp_value(pos, pair, clauses, 2, inner_defs[:], true)
		}
		if len(inner_defs) > 0 {
			return p_comp_value(pos, pair, clauses, 2, inner_defs[:])
		}
		return p_mk(.List_Comp, pos, pair, clauses, 2)
	}
	p_comp_head_leave_not_comp(head)
	append(&pairs, first, value)
	return p_parse_dict_rest(pos, &pairs)
}

// `**m` of a dict display: the pair (marker, m). m is a bitwise-or expression, as in CPython's grammar.
p_parse_dict_unpack :: proc(pairs: ^[dynamic]u32) {
	upos := p_pos()
	p_advance() // **
	marker := p_mk(.None_Lit, upos, 0, 0, 1)
	append(pairs, marker, p_parse_bitor())
}

// The entries of a dict display after its first one: `, key: value` and `, **m`, up to the closing brace.
p_parse_dict_rest :: proc(pos: u32, pairs: ^[dynamic]u32) -> u32 {
	for p_is_op(",") {
		p_advance()
		if p_is_op("}") {
			break
		}
		if p_is_op("**") {
			p_parse_dict_unpack(pairs)
			continue
		}
		key := p_parse_expr()
		if !p_is_op(":") {
			p_fail(p_pos(), "':' expected after dictionary key")
		}
		p_advance()
		append(pairs, key, p_parse_expr())
	}
	if !p_is_op("}") {
		p_unexpected()
	}
	p_advance()
	return p_mk(.Dict_Display, pos, list_add(pairs[:]))
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

p_at_stmt_end :: proc() -> bool {
	return p_kind() == .Newline || p_kind() == .Endmarker || p_is_op(";")
}

// `yield`, `yield e`, `yield a, b` and `yield from e` (F9). The yield expression is the hidden call `__canopy_yield(e)` (e is None for a bare
// `yield`) or `__canopy_yield_from(e)`; the checker and the emitter know both (docs/DESIGN.md "Generators"). The def that holds it becomes a
// generator function (p_gen, set on its Func_Def as Node_Flag.Generator).
p_parse_yield :: proc() -> u32 {
	pos := p_pos()
	if !p_in_func && p_in_lambda == 0 {
		p_fail(pos, "'yield' outside function")
	}
	p_advance() // yield
	p_gen = true
	if p_is_kw(.From) {
		p_advance()
		return cv_call(pos, "__canopy_yield_from", p_parse_expr())
	}
	value := p_mk(.None_Lit, pos)
	if !p_at_stmt_end() && !p_is_op(")") && !p_is_op("]") && !p_is_op("}") && !p_is_op("=") {
		value = p_parse_exprs()
	}
	return cv_call(pos, "__canopy_yield", value)
}

// Annotation: any expression (`int`, `list[int]`, `Optional[int]`, ...); the checker decides which are types.
p_parse_annotation :: proc() -> u32 {
	start_tok := p_tok
	nd := p_parse_expr()
	if p_future_annotations && p_tok > start_tok && start_tok < len(tokens) {
		s0 := tokens.start[start_tok]
		last := p_tok - 1
		s1 := tokens.start[last] + tokens.len[last]
		if s1 >= s0 && int(s1) <= len(source) {
			if p_ann_text == nil {
				p_ann_text = make(map[u32]u32)
			}
			p_ann_text[nd] = intern(string(source[s0:s1]))
		}
	}
	return nd
}

// ---------------------------------------------------------------------------
// Tuple unpacking (milestone 3). An assignment or `for` target that is a tuple or a list is desugared by the parser into plain
// statements, so the checker and the emitter see only names, subscripts and calls:
//   a, b = x, y       ->  __canopy_u1 = x; __canopy_u2 = y; a = __canopy_u1; b = __canopy_u2        (same count, no star: no run-time check)
//   a, *r, c = xs     ->  __canopy_u3 = __canopy_unpack(xs, 3, 1); a = __canopy_u3[0]; r = __canopy_u3[1]; c = __canopy_u3[2]
//   for i, v in it:   ->  for __canopy_u4 in it: i, v = __canopy_u4 (unpacked as above); body
// `__canopy_unpack(x, n, star)` is the hidden builtin Unpack (rt_unpack): ValueError / TypeError with CPython's texts.
// A statement that expands to several statements returns the first and queues the rest in p_pending.
// ---------------------------------------------------------------------------

@(thread_local) p_hidden_count: int
@(thread_local) p_pending: [dynamic]u32

p_hidden_id :: proc() -> u32 {
	p_hidden_count += 1
	return intern(fmt.tprintf("__canopy_u%d", p_hidden_count))
}

p_int_node :: proc(pos: u32, v: i64) -> u32 {
	n := Node{kind = .Int_Lit, pos = pos}
	node_set_bits(&n, u64(v))
	return node_add(n)
}

p_is_target_seq :: proc(e: u32) -> bool {
	return nodes[e].kind == .Tuple_Display || nodes[e].kind == .List_Display
}

p_assign_node :: proc(pos: u32, target: u32, value: u32) -> u32 {
	return node_add(Node{kind = .Assign, pos = pos, a = target, b = value})
}

// Appends to `out` the statements that assign `value` (evaluated once) to `target`.
p_assign_value :: proc(target: u32, value: u32, out: ^[dynamic]u32) {
	t := nodes[target]
	if !p_is_target_seq(target) {
		append(out, p_assign_node(t.pos, target, value))
		return
	}
	elems := list_get(t.a)
	star := -1
	for e, i in elems {
		if nodes[e].kind == .Starred {
			star = i
		}
	}
	v := nodes[value]
	if star < 0 && (v.kind == .Tuple_Display || v.kind == .List_Display) {
		items := list_get(v.a)
		simple := len(items) == len(elems)
		for it in items {
			if nodes[it].kind == .Starred {
				simple = false
			}
		}
		if simple {
			ids := make([]u32, len(items), context.temp_allocator)
			for it, i in items {
				ids[i] = p_hidden_id()
				append(out, p_assign_node(nodes[it].pos, p_mk(.Name, nodes[it].pos, ids[i]), it))
			}
			for e, i in elems {
				p_assign_value(e, p_mk(.Name, nodes[e].pos, ids[i]), out)
			}
			return
		}
	}
	id := p_hidden_id()
	args := make([dynamic]u32, 0, 3, context.temp_allocator)
	append(&args, value, p_int_node(t.pos, i64(len(elems))), p_int_node(t.pos, i64(star)))
	callee := p_mk(.Name, t.pos, intern("__canopy_unpack"))
	call := p_mk(.Call, t.pos, callee, list_add(args[:]))
	append(out, p_assign_node(t.pos, p_mk(.Name, t.pos, id), call))
	for e, i in elems {
		inner := e
		if i == star {
			inner = nodes[e].a
		}
		item := p_mk(.Subscript, nodes[e].pos, p_mk(.Name, nodes[e].pos, id), p_int_node(nodes[e].pos, i64(i)))
		p_assign_value(inner, item, out)
	}
}

// `first = further... = value` where at least one target is a tuple or list. Returns the first statement; the rest are queued.
p_unpack_assign :: proc(pos: u32, first: u32, further: []u32, value: u32) -> u32 {
	out := make([dynamic]u32, 0, 8, context.temp_allocator)
	if len(further) == 0 {
		p_assign_value(first, value, &out)
	} else {
		id := p_hidden_id()
		append(&out, p_assign_node(pos, p_mk(.Name, pos, id), value))
		p_assign_value(first, p_mk(.Name, pos, id), &out)
		for f in further {
			p_assign_value(f, p_mk(.Name, pos, id), &out)
		}
	}
	if len(out) == 0 {
		return p_mk(.Pass, pos)
	}
	for s in out[1:] {
		append(&p_pending, s)
	}
	return out[0]
}

// One item of a `for` target list: `x`, `(a, b)`, or `*rest`.
p_parse_target_item :: proc() -> u32 {
	if p_is_op("*") {
		pos := p_pos()
		p_advance()
		return p_mk(.Starred, pos, p_parse_sum())
	}
	return p_parse_sum() // below comparisons, so that `in` is not read as an operator
}

// The target of a `for` loop or of a comprehension clause: one item, or `a, b, ...` (a Tuple_Display).
p_parse_for_target :: proc() -> u32 {
	start := p_pos()
	first := p_parse_target_item()
	if !p_is_op(",") {
		return first
	}
	items := make([dynamic]u32, 0, 4, context.temp_allocator)
	append(&items, first)
	for p_is_op(",") {
		p_advance()
		if p_is_kw(.In) {
			break
		}
		append(&items, p_parse_target_item())
	}
	return p_mk(.Tuple_Display, start, list_add(items[:]))
}

// An element of an expression list or display: an expression, or `*expression` (a Starred node, accepted only inside assignment targets).
p_parse_item :: proc() -> u32 {
	if p_is_op("*") {
		pos := p_pos()
		p_advance()
		return p_mk(.Starred, pos, p_parse_or())
	}
	return p_parse_expr()
}

// The target of an assignment (`aug`: of an augmented assignment): a name, an attribute or a subscript.
p_check_target :: proc(e: u32, aug: bool = false) {
	n := nodes[e]
	#partial switch n.kind {
	case .Name, .Subscript:
		return
	case .Attribute:
		if !aug && p_cur_self != 0 && p_cls_fn_depth == 1 && nodes[n.a].kind == .Name && nodes[n.a].a == p_cur_self {
			append(&p_static_attrs, n.b)
		}
		return
	case .Tuple_Display, .List_Display:
		if aug {
			p_failf(n.pos, "'%s' is an illegal expression for augmented assignment", "tuple" if n.kind == .Tuple_Display else "list")
		}
		stars := 0
		for el in list_get(n.a) {
			if nodes[el].kind == .Starred {
				stars += 1
				if stars > 1 {
					p_fail(nodes[el].pos, "multiple starred expressions in assignment")
				}
				p_check_target(nodes[el].a)
			} else {
				p_check_target(el)
			}
		}
		return
	case .Starred:
		p_fail(n.pos, "starred assignment target must be in a list or tuple")
	case .Call:
		p_fail(n.pos, "cannot assign to a function call")
	case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit:
		p_fail(n.pos, "cannot assign to a literal")
	}
	p_fail(n.pos, "assignment target must be a name, an attribute or a subscript")
}

p_aug_op :: proc() -> (op: Op, ok: bool) {
	if p_kind() != .Op {
		return .None, false
	}
	switch p_text() {
	case "+=":
		return .Add, true
	case "-=":
		return .Sub, true
	case "*=":
		return .Mul, true
	case "/=":
		return .Div, true
	case "//=":
		return .Floor_Div, true
	case "%=":
		return .Mod, true
	case "**=":
		return .Pow, true
	case "<<=":
		return .Shl, true
	case ">>=":
		return .Shr, true
	case "&=":
		return .Bit_And, true
	case "|=":
		return .Bit_Or, true
	case "^=":
		return .Bit_Xor, true
	case "@=":
		return .Mat_Mul, true
	}
	return .None, false
}

p_parse_simple_stmt :: proc() -> u32 {
	start := p_pos()
	if p_kind() == .Name {
		#partial switch p_cur_kw() {
		case .Pass:
			p_advance()
			return p_mk(.Pass, start)
		case .Break:
			if p_loops == 0 {
				p_fail(start, "'break' outside loop")
			}
			p_advance()
			brk := p_mk(.Break, start)
			append(&p_breaks, brk)
			return brk
		case .Continue:
			if p_loops == 0 {
				p_fail(start, "'continue' not properly in loop (outside loop)")
			}
			p_advance()
			return p_mk(.Continue, start)
		case .Return:
			if !p_in_func {
				p_fail(start, "'return' outside function")
			}
			p_advance()
			value: u32
			if !p_at_stmt_end() {
				value = p_parse_exprs()
			}
			return p_mk(.Return, start, value)
		case .Assert:
			p_advance()
			test := p_parse_named(false)
			msg: u32
			if p_is_op(",") {
				p_advance()
				msg = p_parse_expr()
			}
			return p_mk(.Assert, start, test, msg)
		case .Import:
			return p_parse_import()
		case .From:
			return p_parse_import_from()
		case .Del:
			return p_parse_del()
		case .Raise:
			p_advance()
			exc, cause: u32
			if !p_at_stmt_end() {
				exc = p_parse_expr()
				if p_is_kw(.From) {
					p_advance()
					cause = p_parse_expr()
				}
			}
			return p_mk(.Raise, start, exc, cause)
		case .Global, .Nonlocal:
			// `global a, b` / `nonlocal a, b`: a Pass node with a = 1 (global) or 2 (nonlocal) and b = list ref of the interned names.
			// src/closures.odin consumes and removes these nodes at the end of parse(); no later stage sees them.
			is_global := p_cur_kw() == .Global
			if !is_global && !p_in_func {
				p_fail(start, "nonlocal declaration not allowed at module level")
			}
			p_advance()
			decl_names := make([dynamic]u32, 0, 4, context.temp_allocator)
			append(&decl_names, p_mangle_name(p_expect_ident()))
			for p_is_op(",") {
				p_advance()
				append(&decl_names, p_mangle_name(p_expect_ident()))
			}
			return node_add(Node{kind = .Pass, pos = start, a = 1 if is_global else 2, b = list_add(decl_names[:])})
		case .With:
			p_fail(start, "with statements are not supported")
		case .Async:
			p_fail(start, "'async' must be followed by def, for or with")
		case .Yield:
			return p_mk(.Expr_Stmt, start, p_parse_yield())
		}
	}
	if p_kind() == .Name && p_text() == "lazy" && p_tok_kind(p_tok + 1) == .Name && (p_tok_text(p_tok + 1) == "import" || p_tok_text(p_tok + 1) == "from") {
		// `lazy import m` / `lazy from m import x` (Python 3.15, PEP 810): the same statement, flagged Lazy; the loader decides what that means
		if p_in_func || p_in_class {
			p_fail(start, "lazy imports are only allowed at module level")
		}
		p_advance()
		lazy_stmt := p_parse_import() if p_text() == "import" else p_parse_import_from()
		if nodes[lazy_stmt].kind == .Import_From && nodes[lazy_stmt].d == 1 {
			p_fail(start, "lazy from ... import * is not allowed")
		}
		nodes[lazy_stmt].flags += {.Lazy}
		return lazy_stmt
	}
	if p_kind() == .Name && p_text() == "type" && p_tok_kind(p_tok + 1) == .Name {
		// PEP 695 type alias statement: `type Name[params] = expr`
		j := p_tok + 2
		if p_tok_kind(j) == .Op && p_tok_text(j) == "[" {
			depth := 1
			j += 1
			for j < len(tokens) && depth > 0 {
				if p_tok_kind(j) == .Op {
					t := p_tok_text(j)
					if t == "[" || t == "(" || t == "{" {
						depth += 1
					} else if t == "]" || t == ")" || t == "}" {
						depth -= 1
					}
				}
				j += 1
			}
		}
		if p_tok_kind(j) == .Op && p_tok_text(j) == "=" {
			p_advance() // consume soft keyword 'type'
			alias_pos := p_pos()
			alias_name := p_mangle_name(p_expect_ident())
			if p_is_op("[") {
				p_skip_type_params()
			}
			p_advance() // consume '='
			val := p_parse_exprs()
			return p_mk(.Assign, start, p_mk(.Name, alias_pos, alias_name), val)
		}
	}
	e := p_parse_exprs()
	if p_is_op("=") {
		p_check_target(e)
		p_advance()
		value: u32
		if p_is_kw(.Yield) {
			value = p_parse_yield()
		} else {
			value = p_parse_exprs()
		}
		// chained assignment `a = b = value`: `a` is the first target, the others go into the list in `c`
		further := make([dynamic]u32, 0, 0, context.temp_allocator)
		for p_is_op("=") {
			p_check_target(value)
			append(&further, value)
			p_advance()
			value = p_parse_exprs()
		}
		has_seq := p_is_target_seq(e)
		for f in further {
			if p_is_target_seq(f) {
				has_seq = true
			}
		}
		if has_seq {
			return p_unpack_assign(start, e, further[:], value)
		}
		return node_add(Node{kind = .Assign, pos = start, a = e, b = value, c = list_add(further[:])})
	}
	if p_is_op(":") {
		#partial switch nodes[e].kind {
		case .Name:
		case .Tuple_Display:
			p_fail(nodes[e].pos, "only single target (not tuple) can be annotated")
		case .List_Display:
			p_fail(nodes[e].pos, "only single target (not list) can be annotated")
		case .Attribute, .Subscript:
			// PEP 526: annotated assignment to an attribute or subscript (`self.x: T = v`, `d[k]: T = v`, `obj.x: T`).
			// Attribute and subscript annotations are never added to __annotations__.
			p_advance()
			_ = p_parse_annotation()
			if p_is_op("=") {
				p_advance()
				value: u32
				if p_is_kw(.Yield) {
					value = p_parse_yield()
				} else {
					value = p_parse_exprs()
				}
				if p_is_op("=") {
					p_fail(start, "chained assignment is not supported with an annotation")
				}
				return node_add(Node{kind = .Assign, pos = start, a = e, b = value, c = 0})
			}
			// Annotation without value: evaluate base (and subscript key/slice bounds) for side effects.
			if nodes[e].kind == .Attribute {
				return p_mk(.Expr_Stmt, start, nodes[e].a)
			}
			evals := make([dynamic]u32, 0, 4, context.temp_allocator)
			append(&evals, nodes[e].a)
			idx := nodes[e].b
			if nodes[idx].kind == .Slice {
				if nodes[idx].a != 0 { append(&evals, nodes[idx].a) }
				if nodes[idx].b != 0 { append(&evals, nodes[idx].b) }
				if nodes[idx].c != 0 { append(&evals, nodes[idx].c) }
			} else {
				append(&evals, idx)
			}
			return p_mk(.Expr_Stmt, start, p_mk(.Tuple_Display, start, list_add(evals[:])))
		case:
			p_fail(nodes[e].pos, "illegal target for annotation")
		}
		p_advance()
		ann_tok_start := p_tok
		ann := p_parse_annotation()
		ann_tok_end := p_tok
		ann_str_id: u32
		if p_future_annotations && ann_tok_end > ann_tok_start && ann_tok_start < len(tokens) {
			s0 := tokens.start[ann_tok_start]
			last := ann_tok_end - 1
			if last >= len(tokens) {
				last = len(tokens) - 1
			}
			s1 := tokens.start[last] + tokens.len[last]
			if s1 >= s0 && int(s1) <= len(source) {
				ann_str_id = intern(strings.trim_space(string(source[s0:s1])))
			}
		}
		value: u32
		if p_is_op("=") {
			p_advance()
			value = p_parse_exprs()
			if p_is_op("=") {
				p_fail(start, "chained assignment is not supported with an annotation")
			}
		}
		return node_add(Node{kind = .Ann_Assign, pos = start, a = e, b = ann, c = value, d = ann_str_id})
	}
	if op, ok := p_aug_op(); ok {
		p_check_target(e, true)
		p_advance()
		value := p_parse_exprs()
		return node_add(Node{kind = .Aug_Assign, op = op, pos = start, a = e, b = value})
	}
	return p_mk(.Expr_Stmt, start, e)
}

// del target {',' target} [',']: each target a subscript or an attribute.
p_parse_del :: proc() -> u32 {
	pos := p_pos()
	p_advance()
	targets := make([dynamic]u32, 0, 4, context.temp_allocator)
	for {
		if p_at_stmt_end() {
			p_unexpected()
		}
		tpos := p_pos()
		t := p_parse_expr()
		p_del_add(&targets, t, tpos)
		if p_is_op(",") {
			p_advance()
			if p_at_stmt_end() {
				break
			}
			continue
		}
		break
	}
	return p_mk(.Del, pos, list_add(targets[:]))
}

// dotted_name: NAME ('.' NAME)*, interned as one string.
p_parse_dotted :: proc() -> u32 {
	b := strings.builder_make(context.temp_allocator)
	strings.write_string(&b, intern_get(p_expect_ident()))
	for p_is_op(".") {
		p_advance()
		strings.write_byte(&b, '.')
		strings.write_string(&b, intern_get(p_expect_ident()))
	}
	return intern(strings.to_string(b))
}

// import dotted_name [as NAME] {',' ...}
p_parse_import :: proc() -> u32 {
	pos := p_pos()
	p_advance()
	if p_at_stmt_end() {
		p_fail(p_pos(), "Expected one or more names after 'import'")
	}
	words := make([dynamic]u32, 0, 4, context.temp_allocator)
	for {
		module := p_parse_dotted()
		alias: u32
		if p_is_kw(.As) {
			p_advance()
			alias = p_mangle_name(p_expect_ident())
		} else if p_mangle_prefix != "" {
			ms := intern_get(module)
			if !strings.contains_rune(ms, '.') {
				mangled := p_mangle_name(module)
				if mangled != module {
					alias = mangled
				}
			}
		}
		append(&words, module, alias)
		if p_is_op(",") {
			p_advance()
		} else {
			break
		}
	}
	return p_mk(.Import, pos, list_add(words[:]))
}

// from ['.'*] [dotted_name] import ('*' | '(' names [','] ')' | names)
p_parse_import_from :: proc() -> u32 {
	pos := p_pos()
	p_advance()
	level: u32
	for p_is_op(".") || p_is_op("...") {
		level += 1 if p_text() == "." else 3
		p_advance()
	}
	module: u32
	if p_is_kw(.Import) {
		if level == 0 {
			p_unexpected()
		}
	} else {
		module = p_parse_dotted()
	}
	if !p_is_kw(.Import) {
		p_unexpected()
	}
	p_advance()
	if p_is_op("*") {
		p_advance()
		return node_add(Node{kind = .Import_From, pos = pos, a = module, b = level, d = 1})
	}
	paren := false
	if p_is_op("(") {
		paren = true
		p_advance()
	}
	if !paren && p_at_stmt_end() {
		p_fail(p_pos(), "Expected one or more names after 'import'")
	}
	words := make([dynamic]u32, 0, 4, context.temp_allocator)
	for {
		name := p_expect_ident()
		if level == 0 && module != 0 && intern_get(module) == "__future__" && intern_get(name) == "annotations" {
			p_future_annotations = true
		}
		alias: u32
		if p_is_kw(.As) {
			p_advance()
			alias = p_mangle_name(p_expect_ident())
		} else if p_mangle_prefix != "" {
			mangled := p_mangle_name(name)
			if mangled != name {
				alias = mangled
			}
		}
		append(&words, name, alias)
		if p_is_op(",") {
			p_advance()
			if paren && p_is_op(")") {
				break
			}
			if !paren && p_at_stmt_end() {
				p_fail(p_pos(), "trailing comma not allowed without surrounding parentheses")
			}
			continue
		}
		break
	}
	if paren {
		if !p_is_op(")") {
			p_unexpected()
		}
		p_advance()
	}
	return node_add(Node{kind = .Import_From, pos = pos, a = module, b = level, c = list_add(words[:])})
}

// simple_stmt (';' simple_stmt)* [';'] NEWLINE
p_parse_simple_line :: proc(out: ^[dynamic]u32) {
	for {
		append(out, p_parse_simple_stmt())
		for s in p_pending {
			append(out, s)
		}
		clear(&p_pending)
		if p_is_op(";") {
			p_advance()
			if p_kind() == .Newline || p_kind() == .Endmarker {
				break
			}
			continue
		}
		break
	}
	if p_kind() == .Newline {
		p_advance()
	} else if p_kind() != .Endmarker {
		p_unexpected()
	}
}

// ':' then a block: NEWLINE INDENT statements DEDENT, or simple statements on the same line.
// `what` and `kw_pos` describe the header for the "expected an indented block" message.
p_parse_suite :: proc(what: string, kw_pos: u32) -> u32 {
	if !p_is_op(":") {
		if p_is_op(":=") {
			p_unexpected()
		}
		p_fail(p_pos(), "expected ':'")
	}
	p_advance()
	list := make([dynamic]u32, 0, 8, context.temp_allocator)
	if p_kind() == .Newline {
		p_advance()
		if p_kind() != .Indent {
			line, _ := line_col(kw_pos)
			p_failf(p_pos(), "expected an indented block after %s on line %d", what, line)
		}
		p_advance()
		p_depth += 1
		for p_kind() != .Dedent && p_kind() != .Endmarker {
			p_parse_statement(&list)
		}
		p_depth -= 1
		if p_kind() == .Dedent {
			p_advance()
		}
	} else {
		p_parse_simple_line(&list)
	}
	return list_add(list[:])
}

p_parse_if :: proc() -> u32 {
	Clause :: struct {
		pos, cond, body: u32,
	}
	clauses := make([dynamic]Clause, 0, 4, context.temp_allocator)
	pos := p_pos()
	p_advance()
	cond := p_parse_named(false)
	body := p_parse_suite("'if' statement", pos)
	append(&clauses, Clause{pos, cond, body})
	for p_is_kw(.Elif) {
		epos := p_pos()
		p_advance()
		econd := p_parse_named(false)
		ebody := p_parse_suite("'elif' statement", epos)
		append(&clauses, Clause{epos, econd, ebody})
	}
	else_ref: u32
	if p_is_kw(.Else) {
		epos := p_pos()
		p_advance()
		else_ref = p_parse_suite("'else' statement", epos)
	}
	// an `elif` is an else list holding one `If`; fold from the last clause backwards
	for i := len(clauses) - 1; i > 0; i -= 1 {
		c := clauses[i]
		n := p_mk(.If, c.pos, c.cond, c.body, else_ref)
		else_ref = list_add([]u32{n})
	}
	c := clauses[0]
	return p_mk(.If, c.pos, c.cond, c.body, else_ref)
}

// try ':' suite (except [expr [as NAME]] ':' suite)* [else ':' suite] [finally ':' suite]
// `except T as e:` becomes a handler whose body starts with `e = __canopy_exc()`.
p_parse_try :: proc() -> u32 {
	pos := p_pos()
	p_advance()
	body := p_parse_suite("'try' statement", pos)
	handlers := make([dynamic]u32, 0, 4, context.temp_allocator)
	bare_pos: u32
	for p_is_kw(.Except) {
		hpos := p_pos()
		p_advance()
		if p_is_op("*") {
			p_fail(hpos, "'except*' (exception groups) is not supported")
		}
		if bare_pos != 0 {
			p_fail(bare_pos, "default 'except:' must be last")
		}
		typ: u32
		name: u32
		if p_is_op(":") {
			bare_pos = hpos
		} else {
			typ = p_parse_expr()
			if p_is_op(",") {
				items := make([dynamic]u32, 0, 4, context.temp_allocator)
				append(&items, typ)
				for p_is_op(",") {
					p_advance()
					if p_is_op(":") || p_is_kw(.As) {
						break
					}
					append(&items, p_parse_expr())
				}
				typ = p_mk(.Tuple_Display, nodes[typ].pos, list_add(items[:]))
				if p_is_kw(.As) {
					p_fail(p_pos(), "multiple exception types must be parenthesized when using 'as'")
				}
			}
			if p_is_kw(.As) {
				p_advance()
				name = p_mangle_name(p_expect_ident())
			}
		}
		hbody := p_parse_suite("'except' statement", hpos)
		if name != 0 {
			stmts := make([dynamic]u32, 0, 8, context.temp_allocator)
			callee := p_mk(.Name, hpos, intern("__canopy_exc"))
			call := p_mk(.Call, hpos, callee, list_add([]u32{}))
			append(&stmts, p_assign_node(hpos, p_mk(.Name, hpos, name), call))
			append(&stmts, ..list_get(hbody))
			hbody = list_add(stmts[:])
		}
		append(&handlers, p_mk(.Except_Handler, hpos, typ, name, hbody))
	}
	else_ref, fin_ref: u32
	if len(handlers) > 0 && p_is_kw(.Else) {
		epos := p_pos()
		p_advance()
		else_ref = p_parse_suite("'else' statement", epos)
	}
	if p_is_kw(.Finally) {
		fpos := p_pos()
		p_advance()
		fin_ref = p_parse_suite("'finally' statement", fpos)
	}
	if len(handlers) == 0 && fin_ref == 0 {
		p_fail(p_pos(), "expected 'except' or 'finally' block")
	}
	return node_add(Node{kind = .Try, pos = pos, a = body, b = list_add(handlers[:]), c = else_ref, d = fin_ref})
}

// The `break` statements of the loops being parsed, innermost last: each loop remembers where its own start in this list is. A loop with an
// `else` clause rewrites its breaks (see p_finish_loop); a loop without one just drops them.
@(thread_local) p_breaks: [dynamic]u32

// A loop statement is done (its node is built); the current token is what follows the body. Without `else`, the loop is appended as it is.
// With `else:` (it runs when the loop was not left by `break`) the loop becomes
//   __canopy_uN = False
//   loop        (each of its own `break`s becomes `if True: __canopy_uN = True; break`)
//   if not __canopy_uN: else-body
// The `break`s of the else body belong to the enclosing loop, so the else body is parsed after this loop's breaks were taken off the list.
p_finish_loop :: proc(out: ^[dynamic]u32, loop: u32, base: int) {
	if !p_is_kw(.Else) {
		resize(&p_breaks, base)
		append(out, loop)
		return
	}
	epos := p_pos()
	p_advance()
	flag := p_hidden_id()
	lpos := nodes[loop].pos
	for b in p_breaks[base:] {
		bp := nodes[b].pos
		set := p_assign_node(bp, p_mk(.Name, bp, flag), p_mk(.Bool_Lit, bp, 1))
		brk := p_mk(.Break, bp)
		nodes[b] = Node{kind = .If, pos = bp, a = p_mk(.Bool_Lit, bp, 1), b = list_add([]u32{set, brk})}
	}
	resize(&p_breaks, base)
	else_ref := p_parse_suite("'else' statement", epos)
	append(out, p_assign_node(lpos, p_mk(.Name, lpos, flag), p_mk(.Bool_Lit, lpos, 0)))
	append(out, loop)
	not_flag := node_add(Node{kind = .Unary, op = .Not, pos = epos, a = p_mk(.Name, epos, flag)})
	append(out, p_mk(.If, epos, not_flag, else_ref))
}

p_parse_while :: proc(out: ^[dynamic]u32) {
	pos := p_pos()
	p_advance()
	p_loops += 1
	base := len(p_breaks)
	cond := p_parse_named(false)
	body := p_parse_suite("'while' statement", pos)
	p_loops -= 1
	p_finish_loop(out, p_mk(.While, pos, cond, body), base)
}

p_parse_for :: proc(out: ^[dynamic]u32) {
	pos := p_pos()
	p_advance()
	tpos := p_pos()
	target := p_parse_for_target()
	seq_target := p_is_target_seq(target)
	if seq_target {
		p_check_target(target)
	} else if nodes[target].kind != .Name {
		p_fail(tpos, "the target of a for loop must be a plain name")
	}
	if !p_is_kw(.In) {
		p_fail(p_pos(), "expected 'in'")
	}
	p_advance()
	iter := p_parse_exprs()
	p_loops += 1
	base := len(p_breaks)
	body := p_parse_suite("'for' statement", pos)
	p_loops -= 1
	if seq_target {
		id := p_hidden_id()
		stmts := make([dynamic]u32, 0, 8, context.temp_allocator)
		p_assign_value(target, p_mk(.Name, tpos, id), &stmts)
		append(&stmts, ..list_get(body))
		p_finish_loop(out, p_mk(.For, pos, p_mk(.Name, tpos, id), iter, list_add(stmts[:])), base)
		return
	}
	p_finish_loop(out, p_mk(.For, pos, target, iter, body), base)
}

p_skip_type_params :: proc() {
	p_advance() // consume '['
	depth := 1
	for p_kind() != .Endmarker && depth > 0 {
		if p_kind() == .Op {
			t := p_text()
			if t == "[" || t == "(" || t == "{" {
				depth += 1
			} else if t == "]" || t == ")" || t == "}" {
				depth -= 1
			}
		}
		p_advance()
	}
}

p_parse_def :: proc() -> u32 {
	pos := p_pos()
	was_func := p_in_func
	is_async := p_async_def
	p_async_def = false
	if !was_func && p_in_class && p_depth != 1 {
		p_fail(pos, "a function definition inside a block of a class body (an `if`, `try`, loop) is not supported: write it directly in the class body")
	}
	p_advance()
	if p_kind() != .Name {
		p_unexpected()
	}
	name := p_mangle_name(p_expect_ident())
	if p_is_op("[") {
		p_skip_type_params()
	}
	if !p_is_op("(") {
		p_fail(p_pos(), "expected '('")
	}
	p_advance()
	params := p_parse_params(false)
	if !p_is_op(")") {
		p_unexpected()
	}
	p_advance()
	ret: u32
	if p_is_op("->") {
		p_advance()
		ret = p_parse_annotation()
	}
	saved_loops := p_loops
	p_in_func = true
	p_loops = 0
	saved_self := p_cur_self
	saved_cls_fn := p_cls_fn_depth
	p_cur_self = 0
	if p_cur_class != 0 {
		p_cls_fn_depth += 1
		if len(list_get(params)) > 0 {
			p_cur_self = list_get(params)[0]
		}
	}
	saved_gen := p_gen
	p_gen = false
	saved_nested := p_gen_nested
	p_gen_nested = false
	saved_async := p_in_async
	p_in_async = is_async
	saved_comp_depth := p_comp_await_depth
	saved_bad_pos := p_bad_await_pos
	saved_bad_comp := p_bad_await_is_comp
	saved_aw_cnt := p_await_count
	p_comp_await_depth = 0
	p_bad_await_pos = 0
	p_bad_await_is_comp = false
	body := p_parse_suite("function definition", pos)
	is_gen := p_gen
	is_nested := p_gen_nested
	p_gen = saved_gen
	p_gen_nested = saved_nested
	p_in_async = saved_async
	p_comp_await_depth = saved_comp_depth
	p_bad_await_pos = saved_bad_pos
	p_bad_await_is_comp = saved_bad_comp
	p_await_count = saved_aw_cnt
	p_cur_self = saved_self
	p_cls_fn_depth = saved_cls_fn
	p_in_func = was_func
	p_loops = saved_loops
	// the return annotation of a generator function (`-> Iterator[int]`, or whatever the author wrote) says nothing about what the call
	// returns, a generator object, and python3 does not evaluate it: it is dropped, and the function type is inferred like an unannotated one
	flags: Node_Flags
	if is_gen || is_async {
		flags += {.Generator}
	}
	if is_async {
		flags += {.Coroutine}
	}
	if is_async && is_gen {
		flags += {.Async_Gen}
	}
	if (is_gen || is_async) && is_nested {
		flags += {.Gen_Nested}
	}
	fn := node_add(Node{kind = .Func_Def, pos = pos, a = name, b = params, c = body, d = 0 if (is_gen || is_async) else ret, flags = flags})
	if (is_gen || is_async) && is_nested {
		gen_nested[name] = true
	}
	return fn
}

p_class_attrs :: proc(out: ^[dynamic]u32, cls: u32) {
	body := list_get(nodes[cls].b)
	cname := nodes[cls].a
	kept := make([dynamic]u32, 0, len(body), context.temp_allocator)
	bound := make([dynamic]u32, 0, 4, context.temp_allocator)
	moved := make([dynamic]u32, 0, 4, context.temp_allocator)
	for s in body {
		sn := nodes[s]
		if (sn.kind == .Assign || (sn.kind == .Ann_Assign && sn.c != 0)) && nodes[sn.a].kind == .Name && name_is_hidden_default(nodes[sn.a].a) {
			// Hoisted non-constant default for a method/lambda in this class body: evaluate in source order in the class namespace.
			dval := sn.b if sn.kind == .Assign else sn.c
			cb_rewrite(dval, bound[:], cname)
			append(&moved, s)
			continue
		}
		target, value: u32
		chained: []u32
		if sn.kind == .Assign && nodes[sn.a].kind == .Name && p_all_name_targets(sn.c) {
			target, value = sn.a, sn.b
			chained = list_get(sn.c)
		} else if sn.kind == .Ann_Assign && sn.c != 0 && nodes[sn.a].kind == .Name {
			target, value = sn.a, sn.c
		} else if sn.kind == .Aug_Assign && nodes[sn.a].kind == .Name && cb_is_bound(bound[:], nodes[sn.a].a) {
			// `x += v` after the body bound x: the class attribute is read, combined and stored
			cb_rewrite(sn.b, bound[:], cname)
			attr := node_add(Node{kind = .Attribute, pos = nodes[sn.a].pos, a = p_mk(.Name, nodes[sn.a].pos, cname), b = nodes[sn.a].a})
			append(&moved, node_add(Node{kind = .Aug_Assign, pos = sn.pos, op = sn.op, a = attr, b = sn.b}))
			continue
		} else if sn.kind == .Expr_Stmt && nodes[sn.a].kind != .Str_Lit && nodes[sn.a].kind != .Ellipsis_Lit && !(nodes[sn.a].kind == .Name && nodes[sn.a].a == intern("Ellipsis")) {
			// Non-docstring expression statement in class body (e.g. Lib/calendar.py `_months.insert(0, ...)`): run after the class.
			cb_rewrite(sn.a, bound[:], cname)
			append(&moved, s)
			continue
		} else if sn.kind == .Assign && len(list_get(sn.c)) == 0 && (nodes[sn.a].kind == .Subscript || nodes[sn.a].kind == .Attribute) {
			cb_rewrite(sn.a, bound[:], cname)
			cb_rewrite(sn.b, bound[:], cname)
			append(&moved, s)
			continue
		} else {
			if sn.kind == .Func_Def {
				append(&bound, sn.a)
			}
			append(&kept, s)
			continue
		}
		cb_rewrite(value, bound[:], cname)
		append(&bound, nodes[target].a)
		attr := node_add(Node{kind = .Attribute, pos = nodes[target].pos, a = p_mk(.Name, nodes[target].pos, cname), b = nodes[target].a})
		append(&moved, node_add(Node{kind = .Assign, pos = sn.pos, a = attr, b = value}))
		for other in chained { // `a = b = v`: v is evaluated once, then read back from the first class attribute
			append(&bound, nodes[other].a)
			oattr := node_add(Node{kind = .Attribute, pos = nodes[other].pos, a = p_mk(.Name, nodes[other].pos, cname), b = nodes[other].a})
			again := node_add(Node{kind = .Attribute, pos = nodes[other].pos, a = p_mk(.Name, nodes[other].pos, cname), b = nodes[target].a})
			append(&moved, node_add(Node{kind = .Assign, pos = sn.pos, a = oattr, b = again}))
		}
	}
	if len(moved) == 0 {
		return
	}
	if len(kept) == 0 {
		append(&kept, p_mk(.Pass, nodes[cls].pos))
	}
	nodes[cls].b = list_add(kept[:])
	append(out, ..moved[:])
	needs_set_name := false
	for m in moved {
		mn := nodes[m]
		if mn.kind == .Assign && nodes[mn.a].kind == .Attribute && mn.b != 0 {
			#partial switch nodes[mn.b].kind {
			case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit,
			     .List_Display, .Dict_Display, .Set_Display, .Tuple_Display, .Unary:
			case:
				needs_set_name = true
			}
		}
		if needs_set_name {
			break
		}
	}
	if needs_set_name {
		pos := nodes[cls].pos
		sn_call := p_mk(.Call, pos, p_mk(.Name, pos, intern("__canopy_set_names")), list_add([]u32{p_mk(.Name, pos, cname)}))
		append(out, p_mk(.Expr_Stmt, pos, sn_call))
	}
}

// The further targets of a chained assignment (`a = b = v`, a list ref or 0) are all plain names.
p_all_name_targets :: proc(ref: u32) -> bool {
	for t in list_get(ref) {
		if nodes[t].kind != .Name {
			return false
		}
	}
	return true
}

// `super(...)` after its call has been parsed: `super()` inside a method becomes Super(class name, first parameter), `super(C, self)` keeps its
// two arguments. Anything else is rejected.
p_make_super :: proc(call: u32, start: u32) -> u32 {
	args := list_get(nodes[call].b)
	if nodes[call].c == 0 && len(args) == 0 {
		if p_cur_class == 0 || p_cur_self == 0 || (!p_in_func && p_in_lambda == 0) {
			p_fail(start, "super(): no arguments (zero-argument super() is only supported inside a method of a class)")
		}
		p_used_super = true
		return node_add(Node{kind = .Super, pos = start, a = p_mk(.Name, start, p_cur_class), b = p_mk(.Name, start, p_cur_self)})
	}
	if nodes[call].c == 0 && len(args) == 2 {
		return node_add(Node{kind = .Super, pos = start, a = args[0], b = args[1]})
	}
	p_fail(start, "super() takes no arguments or a class and an instance")
}

// A `class` statement (the current token is `class`; decs are the decorator expressions above it, top to bottom). A class of the static kind goes to
// out as a Class_Def; any other class is a run-time class (rtclass.odin): a class in a function, a block or another class, a class with
// keywords, a decorated class, and a class with a base that is not of the static kind.
p_parse_class :: proc(out: ^[dynamic]u32, decs: []u32) {
	pos := p_pos()
	p_advance()
	raw_name := p_expect_ident()
	name := p_mangle_name(raw_name)
	if p_is_op("[") {
		p_skip_type_params()
	}
	bases: u32
	kws: u32
	if p_is_op("(") {
		if p_tok_kind(p_tok + 1) == .Op && p_tok_text(p_tok + 1) == ")" {
			p_advance()
			p_advance()
		} else {
			callee := p_mk(.Name, pos, name)
			call := p_parse_call(callee, pos) // parse the base list so that syntax errors in it are reported first
			bases = nodes[call].b
			kws = nodes[call].c
		}
	}
	if len(decs) > 0 || kws != 0 || p_in_func || p_in_class || p_depth != 0 || !p_bases_static(bases, out[:]) || p_body_has_class() || p_file_has_set_name() {
		p_rt_class(out, pos, name, raw_name, bases, kws, decs)
		return
	}
	p_in_class = true
	p_cur_class = name
	p_used_super = false
	saved_cls_fn := p_cls_fn_depth
	saved_mangle := p_mangle_prefix
	p_cls_fn_depth = 0
	p_mangle_prefix = p_class_mangle_prefix(raw_name)
	body := p_parse_suite("class definition", pos)
	p_mangle_prefix = saved_mangle
	p_cls_fn_depth = saved_cls_fn
	p_cur_class = 0
	p_in_class = false
	pm_note_class(name, body)
	flags: Node_Flags
	for s in list_get(body) { // `x = property(getx)` in the class body: a descriptor too, whatever the way it was written
		sn := nodes[s]
		if sn.kind == .Func_Def {
			mparams := list_get(sn.b)
			if len(mparams) >= 3 && (param_flags(mparams[1]) & PF_VARARGS) != 0 {
				orig_args := mparams[0]
				self_nm := intern("__canopy_self")
				rest_nm := intern("__canopy_vrest")
				np := make([dynamic]u32, 0, len(mparams) + 3, context.temp_allocator)
				append(&np, self_nm, 0, 0, rest_nm, mparams[1], mparams[2])
				append(&np, ..mparams[3:])
				nodes[s].b = list_add(np[:])
				tup := p_mk(.Tuple_Display, sn.pos, list_add([]u32{p_mk(.Name, sn.pos, self_nm)}))
				concat := node_add(Node{kind = .Binary, op = .Add, pos = sn.pos, a = tup, b = p_mk(.Name, sn.pos, rest_nm)})
				bind := node_add(Node{kind = .Assign, pos = sn.pos, a = p_mk(.Name, sn.pos, orig_args), b = concat})
				nb := make([dynamic]u32, 0, len(list_get(sn.c)) + 1, context.temp_allocator)
				append(&nb, bind)
				append(&nb, ..list_get(sn.c))
				nodes[s].c = list_add(nb[:])
			}
		}
		if sn.kind == .Assign && !(nodes[sn.a].kind == .Name && name_is_hidden_default(nodes[sn.a].a)) && nodes[sn.b].kind == .Call {
			callee := nodes[sn.b].a
			if p_deco_is_name(callee, "property") || p_deco_is_name(callee, "classmethod") || p_deco_is_name(callee, "staticmethod") {
				p_class_decorated = true
			}
		}
	}
	if p_class_decorated {
		flags += {.Decorated}
		p_class_decorated = false
	}
	cls := node_add(Node{kind = .Class_Def, pos = pos, a = name, b = body, e = bases, f = 1 if p_used_super else 0, flags = flags})
	if p_static_classes == nil {
		p_static_classes = make(map[u32]bool)
	}
	p_static_classes[name] = true
	append(out, cls)
	p_class_attrs(out, cls)
}

// `match x:` (a soft keyword): decided from the next token so that `match` stays usable as a name.
p_is_match_stmt :: proc() -> bool {
	if p_kind() != .Name || p_text() != "match" {
		return false
	}
	nt := p_tok_text(p_tok + 1)
	#partial switch p_tok_kind(p_tok + 1) {
	case .Number, .String:
		return true
	case .Name:
		switch nt {
		case "in", "is", "and", "or", "if", "else":
			return false
		}
		return true
	case .Op:
		if nt == "(" || nt == "[" || nt == "{" || nt == "-" || nt == "+" || nt == "~" || nt == "*" {
			k := p_tok + 1
			for p_tok_kind(k) != .Newline && p_tok_kind(k) != .Endmarker {
				k += 1
			}
			return p_tok_kind(k - 1) == .Op && p_tok_text(k - 1) == ":"
		}
	}
	return false
}

// One statement (or one line of `;`-separated simple statements) appended to out.
p_parse_statement :: proc(out: ^[dynamic]u32) {
	hoist_outer := p_hoisted
	p_hoisted = nil
	hoist_base := len(out)
	defer p_flush_hoists(out, hoist_base, hoist_outer)
	pos := p_pos()
	#partial switch p_kind() {
	case .Indent:
		p_fail(pos, "unexpected indent")
	case .Op:
		if p_text() == "@" {
			p_parse_decorated(out)
			return
		}
	case .Name:
		#partial switch p_cur_kw() {
		case .If:
			append(out, p_parse_if())
			return
		case .While:
			p_parse_while(out)
			return
		case .Try:
			append(out, p_parse_try())
			return
		case .For:
			p_parse_for(out)
			return
		case .With:
			p_parse_with(out)
			return
		case .Async:
			p_parse_async(out)
			return
		case .Class:
			p_parse_class(out, nil)
			return
		case .Def:
			p_emit_def(out, p_parse_def())
			return
		case .Empty:
			if p_is_match_stmt() {
				p_parse_match(out)
				return
			}
		}
	}
	p_parse_simple_line(out)
}

// parse: tokens -> flat AST. Fills `nodes`, `extra` and `module_root`.
parse :: proc() {
	parse_counters_reset()
	p_tok = 0
	p_depth = 0
	pm_reset()
	p_set_name_seen = 0 // the names of the classes of the static kind and the scan for __set_name__ belong to one file
	clear(&p_static_classes)
	p_in_func = false
	p_loops = 0
	p_nest = 0
	p_in_async = false
	p_async_def = false
	p_comp_await_depth = 0
	p_bad_await_pos = 0
	p_bad_await_is_comp = false
	p_await_count = 0
	p_in_class = false
	p_mangle_prefix = ""
	p_future_annotations = false
	clear(&p_ann_text)
	// the module's statement list lives in the whole-run arena: the scratch data is freed between statements
	top := make([dynamic]u32, 0, 64)
	for p_kind() != .Endmarker {
		base := len(top)
		p_parse_statement(&top)
		if len(p_modhoist) > 0 { // the defs lifted out of the blocks of that statement go before it
			inject_at_elems(&top, base, ..p_modhoist[:])
			clear(&p_modhoist)
		}
		free_all(context.temp_allocator)
	}
	module_root = node_add(Node{kind = .Module, pos = 0, a = list_add(top[:])})
	closure_convert()
}
