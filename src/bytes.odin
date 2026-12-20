package main

import "core:fmt"
import "core:strings"

// Bytes (runtime/rt_bytes.inc). A bytes literal is the hidden call `__canopy_bytes("<contents>")` (Builtin.Bytes_Lit) that the parser
// makes: its one argument is a Str_Lit whose text holds the bytes of the literal (not necessarily UTF-8). The result is a Value
// (rt_bytes_lit); bytes, bytearray and memoryview have no static type of their own, every operation on them goes through the Value paths
// of the runtime (rt_val_add, rt_val_getitem, rt_val_call_method, ...).

// Method names that only bytes, bytearray, memoryview or int have: a Value receiver may call them (the runtime dispatches by name).
TM_BYTES_NAMES := [?]string{"decode", "hex", "fromhex", "maketrans", "translate", "to_bytes", "from_bytes", "tobytes", "tolist", "release", "take_bytes", "cast"}

TM_INT := [?]Tm_Entry{{"to_bytes", TY_VALUE}, {"bit_length", TY_INT}, {"bit_count", TY_INT}, {"conjugate", TY_INT}, {"is_integer", TY_BOOL}, {"as_integer_ratio", TY_TUPLE}, {"__index__", TY_INT}}   // from_bytes / to_bytes of a big int: F4 (rt_int_to_bytes)

TM_KW_CODEC := [?]string{"encoding", "errors"}
TM_KW_HEX := [?]string{"sep", "bytes_per_sep"}
TM_KW_TOBYTES := [?]string{"length", "byteorder", "signed"}
TM_KW_FROMBYTES := [?]string{"bytes", "byteorder", "signed"}
TM_KW_TRANSLATE := [?]string{"", "delete"}

// The normalized form of a codec name: the one the runtime (by_norm in runtime/rt_bytes.inc) and CPython's encodings.normalize_encoding make,
// each run of characters that are not letters, digits or '.' as one '_', lower case, none at the start or the end.
codec_normalize :: proc(name: string) -> string {
	sb: strings.Builder
	strings.builder_init(&sb, context.temp_allocator)
	punct := false
	for i in 0 ..< len(name) {
		c := name[i]
		alnum := (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c >= 0x80
		if !alnum {
			punct = true
			continue
		}
		if punct && strings.builder_len(sb) > 0 {
			strings.write_byte(&sb, '_')
		}
		punct = false
		if c >= 0x80 {
			continue
		}
		strings.write_byte(&sb, c + 32 if c >= 'A' && c <= 'Z' else c)
	}
	return strings.to_string(sb)
}

// A literal encoding that CPython has and canopy does not implement (utf-7, idna, the multibyte codecs, ...) is a compile error, and so is the
// literal error handler 'namereplace'. The same names in a variable stop at run time with NotImplementedError.
ck_codec_literal :: proc(arg: u32, is_errors: bool) {
	nd := nodes[arg]
	if nd.kind != .Str_Lit {
		return
	}
	if ld_pos_is_lib_or_tp(nd.pos) {
		return
	}
	text := intern_get(nd.a)
	if is_errors {
		if text == "namereplace" {
			fatal(nd.pos, "the error handler 'namereplace' is not supported by canopy (it needs the Unicode character names)")
		}
		return
	}
	norm := codec_normalize(text)
	for k in CODEC_KEYS {
		if k.key == norm && k.status == 2 {
			fatal(nd.pos, "the codec '%s' is not supported by canopy (it has utf-8, ascii, latin-1, utf-16, utf-32, utf-8-sig and the single-byte charmap codecs such as cp1252, iso8859-2 and koi8-r)", text)
		}
	}
}

// The encoding and errors arguments of a call of str.encode or bytes.decode: positional or by keyword.
ck_codec_method_literals :: proc(nd: Node) {
	args := list_get(nd.b)
	if len(args) >= 1 {
		ck_codec_literal(args[0], false)
	}
	if len(args) >= 2 {
		ck_codec_literal(args[1], true)
	}
	kws := list_get(nd.c)
	for i := 0; i + 1 < len(kws); i += 2 {
		switch intern_get(kws[i]) {
		case "encoding":
			ck_codec_literal(kws[i + 1], false)
		case "errors":
			ck_codec_literal(kws[i + 1], true)
		}
	}
}

// The arguments of bytes(...), bytearray(...) and str(object, encoding, errors): at most `maxn` positional ones, and the keywords
// `encoding` and `errors`, which fill the second and third position. The runtime checks the types and the combination.
ck_codec_args :: proc(nd: Node, name: string, maxn: int) {
	args := list_get(nd.b)
	if len(args) > maxn {
		fatal(nd.pos, "%s() takes at most %d arguments (%d given)", name, maxn, len(args))
	}
	for arg in args {
		ck_expr(arg, false)
	}
	kws := list_get(nd.c)
	if len(args) >= 2 {
		ck_codec_literal(args[1], false)
	}
	if len(args) >= 3 {
		ck_codec_literal(args[2], true)
	}
	have_encoding := len(args) >= 2
	have_errors := len(args) >= 3
	for i := 0; i + 1 < len(kws); i += 2 {
		kw := intern_get(kws[i])
		idx := 0
		switch kw {
		case "encoding":
			idx = 1
		case "errors":
			idx = 2
		case:
			fatal(nd.pos, "%s() got an unexpected keyword argument '%s': only encoding= and errors= are supported", name, kw)
		}
		if idx < len(args) {
			fatal(nd.pos, "argument for %s() given by name ('%s') and position (%d)", name, kw, idx + 1)
		}
		if idx == 1 {
			have_encoding = true
		} else {
			have_errors = true
		}
		ck_codec_literal(kws[i + 1], idx == 2)
		ck_expr(kws[i + 1], false)
	}
	if have_errors && !have_encoding && name != "str" {
		fatal(nd.pos, "%s() with errors= and no encoding is not supported", name)
	}
}

// The boxed argument array and count of a call checked by ck_codec_args: the positional arguments, then encoding and errors by keyword.
em_codec_array :: proc(n: Node) -> (string, int) {
	args := list_get(n.b)
	kws := list_get(n.c)
	atoms := make([]string, len(args), context.temp_allocator)
	for arg, k in args {
		atoms[k] = em_lower(arg)
	}
	kwatoms := make([]string, len(kws) / 2, context.temp_allocator)
	for i := 0; i + 1 < len(kws); i += 2 {
		kwatoms[i / 2] = em_lower(kws[i + 1])
	}
	boxed := make([dynamic]string, context.temp_allocator)
	for arg, k in args {
		append(&boxed, em_box(atoms[k], nodes[arg].type))
	}
	for i := 0; i + 1 < len(kws); i += 2 {
		idx := 1 if intern_get(kws[i]) == "encoding" else 2
		for len(boxed) <= idx {
			if n.builtin == .Str && len(boxed) == 1 {
				append(&boxed, "rt_val_str(rt_str_from_cstr(\"utf-8\"))")
			} else {
				append(&boxed, "rt_val_none()")
			}
		}
		boxed[idx] = em_box(kwatoms[i / 2], nodes[kws[i + 1]].type)
	}
	if len(boxed) == 0 {
		return "NULL", 0
	}
	return em_array(boxed[:]), len(boxed)
}

// A bytes literal: rt_bytes_lit(<C string literal>, <length>). The literal is static, so a literal evaluated again is the same object.
em_bytes_lit :: proc(n: Node) -> string {
	text := intern_get(nodes[list_get(n.b)[0]].a)
	sb: strings.Builder
	strings.builder_init(&sb, context.temp_allocator)
	strings.write_string(&sb, "rt_bytes_lit(\"")
	for k in 0 ..< len(text) {
		c := text[k]
		if c >= 0x20 && c < 0x7f && c != '"' && c != '\\' && c != '?' {
			strings.write_byte(&sb, c)
		} else {
			strings.write_byte(&sb, '\\')
			strings.write_byte(&sb, '0' + (c >> 6))
			strings.write_byte(&sb, '0' + ((c >> 3) & 7))
			strings.write_byte(&sb, '0' + (c & 7))
		}
	}
	strings.write_string(&sb, fmt.tprintf("\", %d)", len(text)))
	return em_temp(TY_VALUE, strings.to_string(sb))
}
