package main

import "core:fmt"
import "core:c/libc"
import "core:mem"
import vmem "core:mem/virtual"
import "core:os"
import "core:strings"

// ---------------------------------------------------------------------------
// Arenas. See docs/DESIGN.md "Memory".
//   whole_arena : growing; source text, interned strings, types, symbols. Never freed.
//   token_arena : static, alone holds the token array.
//   node_arena  : static, alone holds the AST node array.
//   extra_arena : static, alone holds the AST list array (u32 words).
//   c_arena     : growing; the generated C text. Destroyed after the file is written.
// The three static arenas reserve ARRAY_RESERVE bytes of address space, so the
// array inside grows in place and never moves.
// ---------------------------------------------------------------------------

ARRAY_RESERVE :: uint(4 << 30)

whole_arena: vmem.Arena
token_arena: vmem.Arena
node_arena:  vmem.Arena
extra_arena: vmem.Arena
c_arena:     vmem.Arena

arena_check :: proc(err: mem.Allocator_Error) {
	if err != nil {
		fmt.eprintln("canopy: cannot reserve address space for an arena")
		os.exit(1)
	}
}

arenas_init :: proc() {
	arena_check(vmem.arena_init_growing(&whole_arena, 64 * mem.Megabyte))
	arena_check(vmem.arena_init_static(&token_arena, ARRAY_RESERVE))
	arena_check(vmem.arena_init_static(&node_arena, ARRAY_RESERVE))
	arena_check(vmem.arena_init_static(&extra_arena, ARRAY_RESERVE))
	arena_check(vmem.arena_init_growing(&c_arena, 16 * mem.Megabyte))
	whole_arena.flags += {.Single_Thread}
	token_arena.flags += {.Single_Thread}
	node_arena.flags += {.Single_Thread}
	extra_arena.flags += {.Single_Thread}
	c_arena.flags += {.Single_Thread}
}

// ---------------------------------------------------------------------------
// Source and diagnostics
// ---------------------------------------------------------------------------

@(thread_local) source:      []byte // the whole file, UTF-8, no NUL bytes (checked by the driver)
@(thread_local) source_path: string
strip_docstrings:            bool // -OO / --strip-docstrings: omit docstrings and set __doc__ = None

// Milestone 4: one entry per source file (the main file and every imported user module).
Source_Unit :: struct {
	path:        string,
	base:        u32, // start offset in `source` when source_is_combined
	length:      u32,
	root:        u32, // Module node
	is_main:     bool,
}

@(thread_local) source_units:       [dynamic]Source_Unit
@(thread_local) source_is_combined: bool
@(thread_local) tl_last_unit:       int
all_source:         [dynamic]byte
unit_line_starts:   [dynamic][]u32

unit_of_pos :: proc(pos: u32) -> int {
	n := len(source_units)
	if n == 0 {
		return 0
	}
	last := tl_last_unit
	if last >= 0 && last < n {
		u := source_units[last]
		if pos >= u.base && pos < u.base + u.length {
			return last
		}
	}
	// source_units are appended in non-decreasing base order; binary search for the unit holding `pos`.
	lo, hi := 0, n - 1
	for lo <= hi {
		mid := lo + (hi - lo) / 2
		u := source_units[mid]
		if pos < u.base {
			hi = mid - 1
		} else if pos >= u.base + u.length {
			lo = mid + 1
		} else {
			tl_last_unit = mid
			return mid
		}
	}
	if hi >= 0 && pos == source_units[hi].base + source_units[hi].length {
		tl_last_unit = hi
		return hi
	}
	for u, i in source_units {
		if pos == u.base + u.length {
			tl_last_unit = i
			return i
		}
	}
	return 0
}

path_at :: proc(pos: u32) -> string {
	if !source_is_combined || len(source_units) == 0 {
		return source_path
	}
	return source_units[unit_of_pos(pos)].path
}

line_col_from_starts :: proc(starts: []u32, end: u32) -> (line: int, col: int) {
	// Binary search for the largest starts[mid] <= end.
	lo, hi := 0, len(starts) - 1
	for lo < hi {
		mid := lo + (hi - lo + 1) / 2
		if starts[mid] <= end {
			lo = mid
		} else {
			hi = mid - 1
		}
	}
	return lo + 1, int(end - starts[lo])
}

// Line (1-based) and byte column (0-based) of a byte offset.
line_col :: proc(offset: u32) -> (line: int, col: int) {
	if source_is_combined && len(source_units) > 0 {
		uidx := unit_of_pos(offset)
		u := source_units[uidx]
		end := min(offset, u.base + u.length)
		if fe_err_catch == nil {
			if len(unit_line_starts) < len(source_units) {
				resize(&unit_line_starts, len(source_units))
			}
			starts := unit_line_starts[uidx]
			if len(starts) == 0 {
				buf := make([dynamic]u32, 0, 64, vmem.arena_allocator(&whole_arena))
				append(&buf, u.base)
				limit := int(u.base + u.length)
				for i := int(u.base); i < limit; i += 1 {
					if source[i] == '\n' {
						append(&buf, u32(i + 1))
					}
				}
				starts = buf[:]
				unit_line_starts[uidx] = starts
			}
			return line_col_from_starts(starts, end)
		}
		line = 1
		line_start := int(u.base)
		for i := line_start; i < int(end); i += 1 {
			if source[i] == '\n' {
				line += 1
				line_start = i + 1
			}
		}
		col = int(end) - line_start
		return
	}
	line = 1
	line_start := 0
	end := min(int(offset), len(source))
	for i in 0 ..< end {
		if source[i] == '\n' {
			line += 1
			line_start = i + 1
		}
	}
	col = end - line_start
	return
}

// Print `file:line:col: error: message` (col is 1-based) and exit with code 1.
// The first compile error aborts the compilation.
fatal :: proc(pos: u32, format: string, args: ..any) -> ! {
	if fe_err_catch != nil && fe_err_catch.active {
		fe_err_catch.pos = pos
		fe_err_catch.message = fmt.aprintf(format, ..args)
		libc.longjmp(&fe_err_catch.jmp, 1)
	}
	progress_clear()
	line, col := line_col(pos)
	fmt.eprintf("%s:%d:%d: error: ", path_at(pos), line, col + 1)
	fmt.eprint(demangle_text(fmt.tprintf(format, ..args)))
	fmt.eprintln()
	ld_fatal_trail(pos)
	os.exit(1)
}

// ---------------------------------------------------------------------------
// Interning: identifiers and string constants share one table. Id 0 is the
// empty string (never a valid identifier). Everything after the lexer compares
// names and string constants by u32 id.
// ---------------------------------------------------------------------------

@(thread_local) intern_names: [dynamic]string
@(thread_local) intern_map:   map[string]u32

intern :: proc(s: string) -> u32 {
	if id, found := intern_map[s]; found {
		return id
	}
	owned := strings.clone(s)
	id := u32(len(intern_names))
	append(&intern_names, owned)
	intern_map[owned] = id
	return id
}

// The loader gives each name of an imported module the prefix `__canopy_m<N>_` (modules_load.odin: ld_mangle). A diagnostic shows the name as the
// user wrote it, so the prefix is taken out of the text of every compile error and warning.
demangle_text :: proc(s: string) -> string {
	marker :: "__canopy_m"
	if !strings.contains(s, marker) {
		return s
	}
	sb: strings.Builder
	strings.builder_init(&sb, context.temp_allocator)
	i := 0
	for i < len(s) {
		if strings.has_prefix(s[i:], marker) {
			k := i + len(marker)
			digits := k
			for k < len(s) && s[k] >= '0' && s[k] <= '9' {
				k += 1
			}
			if k > digits && k < len(s) && s[k] == '_' {
				i = k + 1
				continue
			}
		}
		strings.write_byte(&sb, s[i])
		i += 1
	}
	return strings.to_string(sb)
}

intern_get :: proc(id: u32) -> string {
	return intern_names[id]
}

// Words with a fixed id: interned first, in this order, so id == u32(Name_Id).
Name_Id :: enum u32 {
	Empty, // ""
	// keywords
	False, None, True, And, As, Assert, Async, Await, Break, Class, Continue, Def, Del,
	Elif, Else, Except, Finally, For, From, Global, If, Import, In, Is, Lambda, Nonlocal,
	Not, Or, Pass, Raise, Return, Try, While, With, Yield,
	// builtin functions
	Print, Len, Abs, Min, Max, Int, Float, Str, Bool, Range,
	// dynamic evaluation builtins
	Eval, Exec, Compile, Dunder_Import,
	// other words the compiler looks for
	Sep, End, Dunder_Name, Dunder_Main,
}

NAME_TEXT := [Name_Id]string {
	.Empty = "",
	.False = "False", .None = "None", .True = "True", .And = "and", .As = "as",
	.Assert = "assert", .Async = "async", .Await = "await", .Break = "break",
	.Class = "class", .Continue = "continue", .Def = "def", .Del = "del", .Elif = "elif",
	.Else = "else", .Except = "except", .Finally = "finally", .For = "for", .From = "from",
	.Global = "global", .If = "if", .Import = "import", .In = "in", .Is = "is",
	.Lambda = "lambda", .Nonlocal = "nonlocal", .Not = "not", .Or = "or", .Pass = "pass",
	.Raise = "raise", .Return = "return", .Try = "try", .While = "while", .With = "with",
	.Yield = "yield",
	.Print = "print", .Len = "len", .Abs = "abs", .Min = "min", .Max = "max", .Int = "int",
	.Float = "float", .Str = "str", .Bool = "bool", .Range = "range",
	.Eval = "eval", .Exec = "exec", .Compile = "compile", .Dunder_Import = "__import__",
	.Sep = "sep", .End = "end", .Dunder_Name = "__name__", .Dunder_Main = "__main__",
}

names_init :: proc() {
	for name in Name_Id {
		id := intern(NAME_TEXT[name])
		assert(id == u32(name), "well-known names must be interned first, in order")
	}
}

// ---------------------------------------------------------------------------
// Tokens (struct of arrays). A token is a kind, a start offset and a length.
// ---------------------------------------------------------------------------

Token_Kind :: enum u8 {
	Invalid,
	Name,
	Number,
	String,
	Op,
	Newline,
	Indent,
	Dedent,
	Endmarker,
}

Token :: struct {
	kind:  Token_Kind,
	start: u32,
	len:   u32,
}

@(thread_local) tokens: #soa[dynamic]Token

// A Dict_Display holds `key, value` word pairs. The entry `**m` is the pair (a None_Lit node with c = 1, m): the key is only a marker,
// every tree walker visits it as the plain constant it looks like, and only the checker's display type, the warnings, the identity
// analysis and the emitter read it.
is_dict_unpack_key :: proc(k: u32) -> bool {
	return k != 0 && nodes[k].kind == .None_Lit && nodes[k].c == 1
}

token_text :: proc(i: int) -> string {
	start := tokens.start[i]
	return string(source[start:start + tokens.len[i]])
}

// ---------------------------------------------------------------------------
// AST. Flat array of fixed-size nodes; nodes refer to each other by u32 index;
// index 0 is the invalid node. Variable-length children live in `extra` as
// lists: extra[idx] = word count n, then n words. List ref 0 is the empty list.
// Field meaning per kind is documented in docs/DESIGN.md "AST".
// ---------------------------------------------------------------------------

Node_Kind :: enum u8 {
	Invalid,
	// expressions
	Int_Lit,
	Float_Lit,
	Str_Lit,
	Bool_Lit,
	None_Lit,
	Name,
	Unary,
	Binary,
	Bool_Op,
	Compare,
	If_Exp,
	Call,
	// statements
	Module,
	Expr_Stmt,
	Assign,
	Ann_Assign,
	Aug_Assign,
	If,
	While,
	For,
	Break,
	Continue,
	Pass,
	Return,
	Assert,
	Func_Def,
	// appended in milestone 2 by the parser round (earlier values stay stable). Field meanings: the block comment
	// 'Parser output contract (milestone 2)' at the top of src/parser.odin.
	List_Display,
	Tuple_Display,
	Dict_Display,
	Subscript,
	Slice,
	Attribute,
	Lambda,
	List_Comp,
	Gen_Exp,
	Comp_For,
	Param_Default,
	Class_Def,
	Super, // milestone 5: `super()` / `super(C, self)` (a = the class Name node, b = the receiver Name node); only valid as the object of `.name`
	Starred, // milestone 3: `*target` inside a tuple/list assignment target (a = the target); anywhere else the checker rejects it
	Del,
	Import,
	Import_From,
	Ellipsis_Lit, // `...`: only accepted as a whole item of a subscript (`tuple[int, ...]`); see the parser contract
	Set_Display, // milestone 3: `{a, b}`; a = list ref of element nodes (like List_Display). A List_Comp with c = 1 is a set comprehension, with c = 2 a dict comprehension whose element a is a Tuple_Display of (key, value)
	Try, // milestone 5: a = body list, b = list of Except_Handler nodes (0: none), c = else list (0: none), d = finally list (0: none)
	Except_Handler, // a = exception type expression (0: bare `except:`), b = interned name of `as NAME` (0: none; the parser already put `NAME = __canopy_exc()` first in the body), c = body list
	Raise, // a = exception expression (0: bare `raise`), b = cause expression (0: no `from`; a None_Lit node for `from None`)
	Walrus, // `(name := value)`: a = the target Name node, b = the value expression; the value of the expression is the variable after the store
}

// A parameter word of a Func_Def / Lambda parameter list (the middle word of each `name, annotation, symbol` triple) is
// 0, an annotation expression, or a `Param_Default` node wrapping the default value (and the annotation, if any).
// Returns the annotation node (0 if none) and the default expression node (0 if none).
param_split :: proc(word: u32) -> (annotation: u32, default: u32) {
	if word != 0 && nodes[word].kind == .Param_Default {
		return nodes[word].a, nodes[word].b
	}
	return word, 0
}

Op :: enum u8 {
	None,
	Add,
	Sub,
	Mul,
	Div, // /
	Floor_Div, // //
	Mod,
	Pow,
	And,
	Or,
	Not,
	Neg,
	Pos,
	Eq,
	Ne,
	Lt,
	Le,
	Gt,
	Ge,
	// appended later (values of the earlier ops stay stable)
	Shl, // <<
	Shr, // >>
	Bit_And, // &
	Bit_Or, // |
	Bit_Xor, // ^
	Invert, // unary ~
	In, // Compare only
	Not_In, // Compare only
	Is, // Compare only; the checker accepts it only as `x is None`
	Is_Not, // Compare only; the checker accepts it only as `x is not None`
	Mat_Mul, // @ (Binary and Aug_Assign): an instance's __matmul__ / __rmatmul__ / __imatmul__; every other operand type is a TypeError
}

Builtin :: enum u8 {
	None,
	Print,
	Len,
	Abs,
	Min,
	Max,
	Int,
	Float,
	Str,
	Bool,
	Range, // only valid as the iterable of a `for`
	// appended in milestone 2 (earlier values stay stable)
	Repr, // repr(x) -> str
	Type, // type(x): only valid as the object of `.__name__`
	Isinstance, // isinstance(x, T) -> bool; see "isinstance" in the checker contract
	List, // list(iterable) -> List
	Tuple, // tuple(iterable) -> Tuple
	Sum, // sum(iterable) -> Value (Num when provable)
	Ord, // ord(str) -> int
	Chr, // chr(int) -> str
	Unpack, // milestone 3: hidden `__canopy_unpack(x, n, star)` made by the parser for tuple unpacking: a list of exactly n values (the starred slot holds a list), ValueError / TypeError as CPython
	Dict, // the name `dict`: only valid in annotations and isinstance(); `dict(...)` is rejected
	// appended in milestone 2, round 2 (classes, item 7); see 'Checker output contract: classes (milestone 2)' in src/checker.odin
	Hasattr, // hasattr(o, name) -> bool
	Getattr, // getattr(o, name) / getattr(o, name, default) -> Value
	Setattr, // setattr(o, name, v) -> None
	Delattr, // delattr(o, name) -> None
	Globals, // globals(): only valid as the object of a subscript, `globals()[name]`
	Format, // milestone 3, item 4: format(value, spec=''), and the hidden `<format>(value, spec, conv)` the parser makes for an f-string field -> str (src/fstring.odin)
	// appended in milestone 3, item 2 (see src/iterfn.odin)
	Enumerate, // enumerate(iterable, start=0): an iterator, only valid where an iterable is consumed
	Zip, // zip(*iterables, strict=False): an iterator, only valid where an iterable is consumed
	Sorted, // sorted(iterable, key=None, reverse=False) -> List
	Reversed, // reversed(seq): an iterator, only valid where an iterable is consumed
	// appended in milestone 3, item 6
	Set, // set(iterable) / set() -> TY_SET
	Frozenset, // frozenset(iterable) / frozenset() -> TY_SET
	// milestone 4: math module functions/constants
	Math_Fn,
	Math_Const,
	// milestone 5: exceptions
	Exc_Class, // the name of a built-in exception class (`ValueError`): a Value; called, it makes an instance
	Cur_Exc, // the hidden `__canopy_exc()` the parser puts first in `except T as e:`: the exception being handled
	Not_Implemented, // the name `NotImplemented`: a Value (the runtime singleton returned by special methods)
	Dunder_Debug, // the constant `__debug__`: True
	Ellipsis, // the name `Ellipsis`, and the expression `...` (the parser makes it a Name): a Value, the runtime singleton rt_ellipsis()
	Issubclass, // issubclass(C, D): bool
	// generator expressions, fused (src/genexp.odin)
	Any, // any(iterable) -> bool, stops at the first true item
	All, // all(iterable) -> bool, stops at the first false item
	// closures (src/closures.odin, docs/DESIGN.md "Closures, cells, decorators and descriptors"): hidden calls the closure conversion makes
	Closure, // `__canopy_closure(fn, env_tuple, defaults_tuple, "qualname")`: a function value with an environment (rt_closure_new)
	Cell, // `__canopy_cell()`: a new cell, a one-item list that holds the "not associated with a value" marker
	Cell_Get, // `__canopy_cell_get(cell, "<f|l>name")`: the cell's value, or NameError (f: free variable) / UnboundLocalError (l: local)
	Cell_Del, // `__canopy_cell_del(cell, "<f|l>name")`: `del name` of a captured variable: the cell is emptied, or the same errors as Cell_Get when it is empty already
	Cell_Set, // `__canopy_cell_set(cell, value)`: `(name := value)` of a captured variable: stores the value in the cell and is the value
	// descriptors (runtime/rt_descr.inc): the builtins `property(fget, fset, fdel, doc)`, `classmethod(f)` and `staticmethod(f)`; the parser's decorator desugaring calls them
	Property,
	Classmethod,
	Staticmethod,
	// bytes (src/bytes.odin, runtime/rt_bytes.inc)
	Bytes_Lit, // the hidden `__canopy_bytes("<contents>")` the parser makes for a bytes literal: a Value; the argument is a Str_Lit that holds the bytes
	Bytes, // bytes(...) -> Value
	Bytearray, // bytearray(...) -> Value
	Memoryview, // memoryview(x) -> Value
	// F3 (src/builtins_f3.odin): callable hash id divmod pow round bin oct hex ascii, one runtime call each (runtime/rt_f3.inc)
	Misc_Fn,
	// F9 (src/gen.odin): the hidden calls the parser makes for `yield v` and `yield from it`; the call evaluates to the value that send() delivers (the result of the delegate for yield from)
	Yield,
	Next, // next(it) / next(it, default): rt_next_builtin
	Iter, // iter(x) / iter(callable, sentinel): rt_iter_builtin
	With_Fn, // the hidden calls of the with statement: __canopy_with_enter(m), __canopy_with_exit(m, exc), __canopy_with_exit_none(m)
	Pybridge_Fn, // opt-in --pybridge internal calls: __canopy_pybridge_import(name), __canopy_pybridge_from(mod, mod_name, attr)
	Await, // F12: the hidden call `__canopy_await(x)` the parser makes for `await x`: delegates to the awaitable like `yield from`; the value is its result
	Yield_From,
	Frozendict, // the name `frozendict`: only a class value (`Mapping.register(frozendict)`); a call is a compile error
	Complex_Cls, // the name `complex`: class value (`copyreg.pickle(complex, ...)`); calling it raises NotImplementedError
	Super_Cls, // the name `super`: class value (`copyreg.pickle(super, ...)`); normal `super()` calls are parsed as Node_Kind.Super
	Slice_Cls, // the name `slice`: builtin class value and slice(stop) / slice(start, stop[, step]) constructor
	Sentinel_Cls, // PEP 661 Python 3.15 builtin `sentinel(name, repr=...)`
	Vars, // `vars(obj)` in CPython Lib modules (returns obj.__dict__)
	Eval, // eval(source, globals=None, locals=None)
	Exec, // exec(source, globals=None, locals=None, *, closure=None)
	Compile, // compile(source, filename, mode, flags=0, dont_inherit=False, optimize=-1)
	Dunder_Import, // __import__(name, globals=None, locals=None, fromlist=(), level=0)
	Object_Cls, // the name `object` where it is a value or a call (`object()`, `object.__new__`); a symbol made on first use (ck_object_symbol)
	Map, // the name `map`: the class value, and map(f, it, ...) a call of it (runtime/rt_core_itertools.inc)
	Filter, // the name `filter`: the class value, and filter(f, it) a call of it (runtime/rt_core_itertools.inc)
	Open, // the builtin `open(...)`: native _io.open (runtime/rt_core_io.inc)
	Cls_Set_Names, // internal: `__canopy_set_names(cls)` invokes __set_name__ on descriptor class attributes of a static class
	Mod_Set, // internal: `__canopy_mod_set(mod, name, var)` stores var on mod if bound (no try/except NameError setjmp)
	Cls_Prepare, // hidden `__canopy_prepare(meta, name, bases, **kw)` for PEP 3115 metaclass __prepare__
	Cls_Ns_Req, // hidden `__canopy_ns_req(ns, key)` for class-body LOAD_NAME with no enclosing binding
	Cls_Ns_Set, // hidden `__canopy_ns_set(ns, key, val)` for class-body walrus store into ns
	Mod_New, // hidden `__canopy_mkmod(name)` for synthesizing a runtime module object for a pure-Python module
	Mod_Star, // hidden `__canopy_mod_star(dst, src)` for copying public attributes from a dynamic/CFFI module
	Mod_Star_Get, // hidden `__canopy_star_get(m0, ..., name)` for runtime free-name lookup after `from <dyn> import *`
	Aiter, // aiter(async_iterable)
	Anext, // anext(async_iterator[, default])
}

// Method ids of a method call `recv.m(args)`; the checker stores `u32(Method)` in `Call.d` of the call node
// (0 = not a method call). The receiver is the object of the callee's attribute node.
Method :: enum u32 {
	None,
	List_Append, // List/Value receiver: append(x) -> None
	Dict_Keys, // Dict/Value receiver: keys() -> Value (a view)
	Dict_Values, // values()
	Dict_Items, // items()
	Str_Upper, // Str receiver: upper() -> str
	Str_Lower, // lower()
	Value_Method, // receiver of static type Value: the runtime dispatches by name (the name is the callee attribute's name); result Value
	// appended in milestone 2, round 2 (item 5)
	Call_Value, // `Call.d` of a call whose callee is a value, not a function name: see 'Checker output contract: instances and function values'
	// appended in milestone 2, round 2 (classes)
	User_Direct, // static receiver Instance(C), a method defined by `def`, not a slot: direct C call; Call.e = cmethods index
	Construct, // `C(args)`: Call.e = class id; the result type is Instance(C)
	// appended in milestone 5 (class core)
	Construct_Dyn, // `C(args)` of a hierarchy class (Class_Info.dyn): Call.e = class id; the runtime builds the instance (rt_val_call on the class value); result Value
	Super_Call, // `super().m(args)`: the callee is Attribute(Super); Call.e = class id of the Super node's class (0-based + 1)
}

// Bits of the kind mask the checker stores in `Call.d` of an `isinstance(x, T)` call.
ISA_INT   :: u32(1)
ISA_FLOAT :: u32(2)
ISA_BOOL  :: u32(4)
ISA_STR   :: u32(8)
ISA_LIST  :: u32(16)
ISA_DICT  :: u32(32)
ISA_TUPLE :: u32(64)
ISA_CLASS :: u32(128) // at least one member of the type argument is a user class (the Name nodes carry `.c` = class id + 1)
ISA_BYTES :: u32(256)
ISA_BYTEARRAY :: u32(512)
ISA_MEMVIEW :: u32(1024)
ISA_DYN :: u32(2048) // the type argument is computed at run time (a variable, type(x), a nested tuple, a literal): rt_f3_isinstance decides; Call.e stays 0
ISA_OBJECT :: u32(4096) // the type argument has `object` as a member: every value is an instance (Call.e = 1)
ISA_NONE :: u32(8192) // the type argument has `None` as a member of a PEP 604 union (`int | None`): a None value is an instance (NoneType)
ISA_COMPLEX :: u32(16384) // the type argument has `complex` as a member

Node_Flag :: enum u8 {
	Cond, // set by the checker: the value of this expression is only used for its truth
	Maybe_Unbound, // set by the checker on a Name read that is not definitely assigned: the emitter checks the symbol's "set" flag at run time
	Rt_Error, // milestone 2 (P2): the operation of this node is ill-typed for the static types of a specialised copy: see 'Checker output contract: instances and function values'
	Bad_Arity, // set by the checker on a Call of a constructor or of a direct method call with a wrong number of arguments: evaluate everything, then raise TypeError
	Global_Target, // set by src/closures.odin on a Name that is the target of an assignment in a scope that declares the name `global`: the target is the module variable
	Decorated, // set by the parser on a Class_Def whose body had decorated members (descriptors stored on the class by statements after it): the class is a hierarchy class (`dyn`)
	Big_Lit, // set by the parser on an Int_Lit that does not fit in int64: `c` is the interned decimal text (with a leading '-'), a/b hold the nearest i64 (saturated)
	Imag_Lit, // set by the parser on a Float_Lit that represents an imaginary literal (`1j`, `3.5j`): payload is the imaginary part f64
	Generator, // set by the parser on a Func_Def whose body holds a `yield` / `yield from` (F9): the function is a generator function; the yields are the hidden calls `__canopy_yield(v)` / `__canopy_yield_from(it)`
	Coroutine, // F12: set by the parser on the Func_Def of an `async def` (also flagged Generator: the body is a frame like a generator's): the call returns a coroutine object
	Async_Gen, // F12: an `async def` whose body holds a `yield`: the call returns an async generator object
	Lazy, // F12: set on an Import / Import_From written `lazy import ...` (PEP 810): the module is resolved on first use
	Cls_Ns_Lookup, // set by the checker on a Name / Cell_Get inside a runtime class body: check ns first, fall back to enclosing value
	Async_For, // PEP 530: set on a Comp_For node written `async for ...`
	Comp_Scope, // PEP 530/572: set on a hoisted comprehension/genexp Func_Def so `:=` binds in the enclosing non-comprehension scope
	Gen_Nested, // set on a Func_Def whose temporaries must live in the generator/coroutine frame
}
Node_Flags :: bit_set[Node_Flag;u16]

Node :: struct {
	kind:    Node_Kind,
	op:      Op, // operator for Unary, Binary, Bool_Op, Aug_Assign
	builtin: Builtin, // set by the checker on Call nodes that call a builtin
	flags:   Node_Flags,
	type:    Type_Id, // set by the checker on every expression node
	pos:     u32, // byte offset of the first token of the node
	a, b, c, d, e: u32,
	f:       u32, // Call: the bound-argument plan of a user call (see src/callbind.odin), or the interned TypeError text when Bad_Arity is set
}

@(thread_local) nodes: [dynamic]Node
@(thread_local) extra: [dynamic]u32
nodes_base: rawptr
extra_base: rawptr
@(thread_local) module_root: u32 // index of the Module node, set by the parser

ast_init :: proc() {
	nodes = make([dynamic]Node, 0, 1024, vmem.arena_allocator(&node_arena))
	extra = make([dynamic]u32, 0, 1024, vmem.arena_allocator(&extra_arena))
	append(&nodes, Node{}) // index 0: the invalid node
	append(&extra, 0) // index 0: the empty list
	nodes_base = raw_data(nodes)
	extra_base = raw_data(extra)
}

// The arrays must never have moved: slices handed out by list_get stay valid.
ast_verify_stable :: proc() {
	assert(nodes_base == rawptr(raw_data(nodes)), "node array moved")
	assert(extra_base == rawptr(raw_data(extra)), "extra array moved")
}

node_add :: proc(n: Node) -> u32 {
	idx := u32(len(nodes))
	append(&nodes, n)
	return idx
}

// Store a list in `extra`, return its ref. The empty list is ref 0.
list_add :: proc(items: []u32) -> u32 {
	if len(items) == 0 {
		return 0
	}
	idx := u32(len(extra))
	append(&extra, u32(len(items)))
	append(&extra, ..items)
	return idx
}

list_get :: proc(ref: u32) -> []u32 {
	count := extra[ref]
	return extra[ref + 1:ref + 1 + count]
}

// 64-bit payloads of Int_Lit (i64) and Float_Lit (f64 bits): low word in a, high word in b.
node_set_bits :: proc(n: ^Node, bits: u64) {
	n.a = u32(bits & 0xffff_ffff)
	n.b = u32(bits >> 32)
}

node_bits :: proc(n: Node) -> u64 {
	return u64(n.b) << 32 | u64(n.a)
}

node_i64 :: proc(n: Node) -> i64 {
	return i64(node_bits(n))
}

node_f64 :: proc(n: Node) -> f64 {
	return transmute(f64)node_bits(n)
}

// ---------------------------------------------------------------------------
// Types. Type_Id indexes `types`. The first six entries are fixed.
// ---------------------------------------------------------------------------

Type_Id :: u32

Type_Kind :: enum u8 {
	Invalid,
	None,
	Bool,
	Int,
	Float,
	Str,
	Func, // a = return type, b = list ref of parameter types
	Num, // value that is an int or a float, decided by a run-time tag (rt_num); see docs/DESIGN.md
	// appended in milestone 2 (earlier values stay stable)
	Value, // general tagged value (C type rt_val); TY_VALUE
	List, // C type rt_list *; elements are Value; TY_LIST
	Dict, // C type rt_dict *; TY_DICT
	Tuple, // C type rt_tuple *; TY_TUPLE
	Instance, // a = class id (declared now, used in a later round)
	Class_Obj, // a = class id: the class itself as a value (later round)
	Type_Obj, // the result of type(x): only `.__name__` may be applied to it; TY_TYPE_OBJ
}

Type :: struct {
	kind: Type_Kind,
	a, b: u32,
}

TY_INVALID :: Type_Id(0)
TY_NONE    :: Type_Id(1)
TY_BOOL    :: Type_Id(2)
TY_INT     :: Type_Id(3)
TY_FLOAT   :: Type_Id(4)
TY_STR     :: Type_Id(5)
TY_NUM     :: Type_Id(6)
TY_VALUE   :: Type_Id(7)
TY_LIST    :: Type_Id(8)
TY_DICT    :: Type_Id(9)
TY_TUPLE   :: Type_Id(10)
TY_TYPE_OBJ :: Type_Id(11)
// The result of dict.keys() / values() / items(): a Value (kind .Value, C type rt_val) with its own id, so that the checker can
// keep it out of every place where it would become an ordinary Value (see ck_view_ok in checker.odin).
TY_VIEW :: Type_Id(12)
// A set or frozenset: a Value (kind .Value, C type rt_val, tag RT_T_SET) with its own id, so that the checker knows `{1, 2}`, `set(x)`
// and a `set[int]` annotation hold a set (the runtime tells set and frozenset apart).
TY_SET :: Type_Id(13)
// A complex number: a Value (kind .Value, C type rt_val, tag RT_T_COMPLEX) with its own id, so that imaginary literals, `complex(...)`,
// `complex` annotations, `z.real`/`z.imag`/`z.conjugate()`, `abs(z)`, and complex `**`/`pow` have precise static knowledge.
TY_COMPLEX :: Type_Id(14)

// Tag bits of a Num type's mask (docs/DESIGN.md "tag sets"). `types[t].a` of a Type_Kind.Num entry holds the mask
// (0 in the generic TY_NUM entry means {int, float}). A mask with one bit is the plain type, never a Num entry.
NUM_INT   :: u32(1)
NUM_FLOAT :: u32(2)
NUM_BOOL  :: u32(4)

// The type of a value that is one of the numeric kinds in `mask`: a single bit gives int / float / bool,
// {int, float} is TY_NUM, any other mask gets its own Num entry (found or created, so equal masks share one id).
type_num :: proc(mask: u32) -> Type_Id {
	switch mask {
	case NUM_INT:
		return TY_INT
	case NUM_FLOAT:
		return TY_FLOAT
	case NUM_BOOL:
		return TY_BOOL
	case NUM_INT | NUM_FLOAT:
		return TY_NUM
	}
	for i in 0 ..< len(types) {
		if types[i].kind == .Num && types[i].a == mask {
			return Type_Id(i)
		}
	}
	id := Type_Id(len(types))
	append(&types, Type{.Num, mask, 0})
	return id
}

types: [dynamic]Type

types_init :: proc() {
	append(&types, Type{.Invalid, 0, 0})
	append(&types, Type{.None, 0, 0})
	append(&types, Type{.Bool, 0, 0})
	append(&types, Type{.Int, 0, 0})
	append(&types, Type{.Float, 0, 0})
	append(&types, Type{.Str, 0, 0})
	append(&types, Type{.Num, 0, 0})
	append(&types, Type{.Value, 0, 0})
	append(&types, Type{.List, 0, 0})
	append(&types, Type{.Dict, 0, 0})
	append(&types, Type{.Tuple, 0, 0})
	append(&types, Type{.Type_Obj, 0, 0})
	append(&types, Type{.Value, 1, 0})
	append(&types, Type{.Value, 2, 0})
	append(&types, Type{.Value, 3, 0})
}

// Function types are not shared: every def gets its own entry.
type_func :: proc(ret: Type_Id, params: []Type_Id) -> Type_Id {
	id := Type_Id(len(types))
	append(&types, Type{.Func, ret, list_add(params)})
	return id
}

type_name :: proc(t: Type_Id) -> string {
	switch types[t].kind {
	case .Invalid:
		return "<invalid>"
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
	case .Func:
		return "function"
	case .Num:
		return "float"
	case .Value:
		if t == TY_SET {
			return "set"
		}
		if t == TY_COMPLEX {
			return "complex"
		}
		return "object"
	case .List:
		return "list"
	case .Dict:
		return "dict"
	case .Tuple:
		return "tuple"
	case .Instance:
		return intern_get(classes[types[t].a].name)
	case .Class_Obj, .Type_Obj:
		return "type"
	}
	return "<invalid>"
}

// ---------------------------------------------------------------------------
// Symbols. Index 0 is invalid. Created and filled by the checker; Name nodes
// and Func_Def nodes point at them by index.
// ---------------------------------------------------------------------------

Sym_Kind :: enum u8 {
	Invalid,
	Builtin, // print, len, ...; `builtin` says which
	Func, // a module-level def; `node` is its Func_Def node, `type` its Func type
	Global, // module-level variable
	Local, // function-level variable
	Param, // function parameter
	Comp_Var, // milestone 2: the loop variable of a comprehension (`Comp_For.d`); `func` = enclosing Func_Def node or 0 at module level; the emitter declares it as a C local of the enclosing C function
	Class, // milestone 2, round 2: a module-level `class`; `node` = its Class_Def node, `type` = Class_Obj(class id)
	Method, // milestone 2, round 2: a method defined by `def` inside a class; `node` = its Func_Def node, `type` = its Func type (first parameter = the receiver)
}

// `Attribute.d` (and `Call.d` of hasattr/getattr/setattr/delattr): how the attribute is reached (milestone 2, round 2: see the
// block comment 'Checker output contract: classes (milestone 2)' in src/checker.odin).
ATTR_NONE       :: u32(0) // not classified: only `type(x).__name__` (an Attribute whose object is a Call of builtin Type)
ATTR_FIELD      :: u32(1) // the object has static type Instance(C) and the name is a field of C: `e` = index into classes[C].fields
ATTR_DYNAMIC    :: u32(2) // generic run-time access by name on the boxed object (rt_val_getattr / setattr / hasattr / delattr); e = 0
ATTR_CLASS_ATTR :: u32(3) // the object is the class itself (a Name of kind Class; `c` = class id): `e` = index into classes[C].cattrs
ATTR_CLASS_SLOT :: u32(4) // the object is the class itself and the name is a method that `def` defines in C: `c` = class id, `e` = cmethods index
ATTR_COMPUTED   :: u32(5) // hasattr / getattr / setattr / delattr only: the name is not a constant string
ATTR_SYS_ARGV   :: u32(6) // `sys.argv` (the checker allows it only as the operand of len() and of a subscript that never reaches index 0): type list, the C value is rt_argv
ATTR_MODULE_CONST :: u32(7) // `math.pi` etc: e = const id; the C value is rt_math_const(e)
ATTR_SUPER      :: u32(8) // `super().name` as a value: the object is a Super node

GLOBALS_ACCESS :: u32(1) // `Subscript.c` of `globals()[key]`
GLOB_READ      :: u8(1) // Symbol.glob: a `globals()[...]` read may address this module-level name
GLOB_WRITE     :: u8(2) // Symbol.glob: a `globals()[...] = v` store may replace this module-level name

// An instance field. All fields have static type Value (P1).
Class_Field :: struct {
	name:    u32, // interned
	flag:    bool, // the field may be absent at some time: the instance struct keeps a uint8_t present flag for it
	outside: bool, // the field exists only because some code outside the class's own methods assigns it (`p.label = ...`)
}

// A class attribute that is not a method (`Config.debug = True`): a Value with a present flag (the runtime rt_cattr).
Class_Attr :: struct {
	name: u32, // interned
}

// A base class of a hierarchy class: a user class (cid >= 0) or a built-in exception class (cid = -1, name = its interned name).
Class_Base :: struct {
	cid:  int,
	name: u32,
	native: bool, // a native class (src/native.odin): `name` is the interned C descriptor, for example rt_nc__random_Random
}

// A method defined by `def` in a class body.
Class_Method :: struct {
	name:      u32, // interned
	cls:       u32, // class id
	node:      u32, // Func_Def node
	sym:       u32, // Sym_Kind.Method symbol; types[sym.type] is the Func type whose parameter 0 is the receiver
	slot:      bool, // `C.name = v` assigns it somewhere: never a direct call, calls go through the class slot at run time
	is_init:   bool, // `__init__`
	live:      bool, // reachable: emit C prototype and body
	needs_slot: bool, // dynamically reachable: emit RT_SLOT, __thunk, __fn, __pn, __dflt, __sig, rt_class_define, GC roots
}

Class_Info :: struct {
	name:      u32, // interned
	display_name: u32, // interned Python name when `name` is a mangled module-local name (milestone 4)
	node:      u32, // Class_Def node
	sym:       u32, // Sym_Kind.Class symbol
	inst_type: Type_Id, // Instance(class id)
	cls_type:  Type_Id, // Class_Obj(class id)
	fields:    [dynamic]Class_Field, // instance fields, in struct order
	cattrs:    [dynamic]Class_Attr,
	methods:   [dynamic]u32, // indexes into cmethods, in source order
	init:      u32, // cmethods index of __init__, 0 = none
	dyn:       bool, // milestone 5: a class in an inheritance hierarchy, or one that defines special methods: its instances have static type Value, nothing is a struct field and every method is called through the class slots at run time
	bases:     [dynamic]Class_Base, // the base classes, in source order (empty: only `object`)
	by_name:   bool, // a computed-name setattr / delattr (or a receiver of unknown class) can reach this class
	all_flags: bool, // every field has a present flag (a delete through a computed name can reach this class)
}

classes:  [dynamic]Class_Info // index = class id (0-based, in the order of the module-level `class` statements)
cmethods: [dynamic]Class_Method // index 0 is unused (0 means "no method")

Symbol :: struct {
	name:    u32, // interned name
	kind:    Sym_Kind,
	builtin: Builtin,
	type:    Type_Id,
	func:    u32, // Func_Def node that owns a Local/Param; 0 for module level
	node:    u32, // node that declares it
	needs_set_flag: bool, // set by the checker when some read of it is Maybe_Unbound: the emitter keeps a `py_<name>_set` flag
	walrus: bool, // set by the checker when an assignment expression assigns it: the emitter reads it into a temp
	glob: u8, // GLOB_READ / GLOB_WRITE bits of a module-level Global or Func symbol that `globals()[...]` can address
}

symbols: [dynamic]Symbol

sym_add :: proc(s: Symbol) -> u32 {
	idx := u32(len(symbols))
	append(&symbols, s)
	return idx
}

// ---------------------------------------------------------------------------
// Per-run setup shared by the driver.
// ---------------------------------------------------------------------------

globals_init :: proc() {
	names_init()
	types_init()
	ast_init()
	append(&symbols, Symbol{}) // index 0: the invalid symbol
}
