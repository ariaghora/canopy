package main

/*
Checker output contract: what the emitter may rely on after `check()` has returned.
(`check()` calls `fatal` on the first problem, so a program that gets this far is fully accepted.)

=====================================================================================================================
MILESTONE 2 (gradual typing). Everything in this section OVERRIDES the milestone-1 text further down where they differ.
=====================================================================================================================

TYPES. Fixed ids: TY_NONE 1, TY_BOOL 2, TY_INT 3, TY_FLOAT 4, TY_STR 5, TY_NUM 6 ({int,float}), TY_VALUE 7, TY_LIST 8, TY_DICT 9,
  TY_TUPLE 10, TY_TYPE_OBJ 11. Further Num masks ({int,bool} 5, {float,bool} 6, {int,float,bool} 7) are created before any function
  type, so their ids are stable. C types: Value and every Num -> rt_val (Num is a Value restricted to numeric tags; Num -> Value needs no
  code), List -> rt_list *, Dict -> rt_dict *, Tuple -> rt_tuple *. TY_TYPE_OBJ never reaches the emitter as a value (see type() below).
  `types[t].kind == .Value` is how the emitter recognises a Value. Instance / Class_Obj kinds exist but are not produced yet.
  Containers hold Value elements; reading an element gives a Value.

EVERY expression node has its FINAL type in `Node.type`. Name nodes (reads and assignment targets) carry the symbol's JOINED type
  (the flow-insensitive join over all assignments anywhere in the scope, see WIDENING). `Symbol.type` is the same.

WIDENING. An UNANNOTATED variable (module or function level) has the join of everything stored into it: equal types -> that type;
  two members of {int,float,bool} (or Num types) -> the Num type of the union of the tags; anything else (str, None, containers,
  Value, mixed) -> TY_VALUE. Declared variables (annotated variables, all parameters) keep their declared type; a declared
  `Union[...]`/`Optional[...]` is TY_VALUE; `list`/`list[X]` TY_LIST, `dict`/`dict[K,V]` TY_DICT, `tuple`/`tuple[...]` TY_TUPLE
  (arguments are checked and ignored). A declared `int`/`float` slot that a Value can reach becomes the Num of its allowed tags
  (`int`: {int,bool}, `float`: {float,int,bool}), exactly like the milestone-1 slot growth. Unannotated function parameters and
  missing return annotations are still rejected in this round (item 4).

CONVERSIONS. The checker inserts no conversion nodes: wherever an expression of type S is stored into / passed to / returned as a place
  of type D and S != D, the emitter converts S -> D. Places: Assign / Ann_Assign / Aug_Assign targets (also chained), the `for` target,
  call arguments, Return values, If_Exp branches and value-context And/Or operands (D = the node's type), display elements, subscript-store
  values, `append` arguments, comprehension elements (D = Value for every element/key/value/argument of a container operation),
  operands of a dynamic operator (D = Value). Conversions that occur: plain int/float/bool/str/None/List/Dict/Tuple -> Value: box;
  Num -> Value: none; Value -> Num: none (same C type; the run-time tag check against the mask is optional); Value -> plain scalar /
  List / Dict / Tuple: unbox with the checked unboxers (TypeError at run time on a tag mismatch); S == D: none; the milestone-1
  conversions (int/bool -> float or Num slot ...) are unchanged. `Value` is never converted implicitly to a different static type
  by the checker: Value -> declared `int` slot is accepted (the slot becomes Num), Value -> `str`/`list`/... slot is accepted.

DYNAMIC OPERATORS. An operation is DYNAMIC when an operand has static type Value, List, Dict or Tuple (`ck_is_dyn`). Dynamic Binary:
  the emitter boxes both operands (coerce to Value), calls rt_val_<op>, and converts the Value result to the node's type. Binary
  result types: an operand of type Value -> Value; List + List -> List; List * int-like and int-like * List -> List; Tuple + Tuple ->
  Tuple; Tuple * int-like / int-like * Tuple -> Tuple (int-like: int, bool, Num without float tag); any other container combination
  is a compile error. Unary Neg/Pos/Invert of a Value -> Value; of a container -> compile error; Not -> bool for any type.
  Dynamic Compare link (Eq Ne Lt Le Gt Ge, In, Not_In): both operands boxed, rt_val_eq/ne/lt/le/gt/ge / rt_val_contains; result bool.
  Compare links with two plain scalar operands keep the milestone-1 rules and errors. `in` / `not in`: the right operand is str, List,
  Tuple, Dict or Value (anything else is a compile error `argument of type 'int' is not iterable`); a str right operand needs a str or
  Value left operand; for Dict / Value / Tuple / List the left operand is any type except a statically List / Dict key into a Dict.
  `x is None` / `None is x` / `is not`: one side is a None_Lit node; the other side's STATIC type decides: None -> constant True; Value ->
  run-time test `tag == RT_T_NONE`; Num or any other type -> constant False (Is_Not inverted); the other operand is still evaluated once.
  Aug_Assign with Add or Mul on a target of static type List or Value must use the in-place protocol of the runtime (a list `+=` extends
  the list in place; `a = [1]; b = a; a += [2]` changes b): rt_val_iadd / rt_val_imul if the runtime provides them, else this is a
  runtime gap (reported). Everything else (`x += 1` on ints) is the milestone-1 path.

SUBSCRIPTS. Subscript(a = object, b = index). Index node of kind Slice: slice; parts (a lower, b upper, c step; 0 = absent) have a static
  type int / bool / Num without float tag / Value (float and every other type are compile errors). Result types: str[int] -> str,
  str[slice] -> str, List[slice] -> List, Tuple[slice] -> Tuple, Value[slice] -> Value, Dict/others[slice] -> compile error. A non-slice
  index: str[int] -> str (index int-like or Value), List[int-like|Value] -> Value, Tuple[int-like|Value] -> Value, Dict[any] -> Value,
  Value[any] -> Value; a str/list/tuple indexed by a non-int static type is a compile error. A Tuple_Display index (`d[1, 2]`) is a Tuple
  value (a dict key). A subscript used as an assignment / augmented-assignment target has `type` = TY_VALUE (the element slot); its
  object must be List, Dict or Value (str and tuple are compile errors; slice targets `x[a:b] = v` are compile errors).
  `del x[k]`: Del(a = list ref of targets); each target is a Subscript with object List, Dict or Value and a non-slice index.

DISPLAYS. List_Display -> List, Tuple_Display -> Tuple, Dict_Display -> Dict; every element, key and value is converted to Value;
  a static List or Dict key is a compile error (unhashable type). Elements are evaluated left to right (dict: key then value, in order).

COMPREHENSIONS. List_Comp -> type List. Gen_Exp is accepted ONLY as the sole argument of a call to sum, list, tuple, min or max and then
  has type List (evaluated eagerly; the call consumes it as a list). Layout: a = element expression, b = list ref of Comp_For nodes
  (outermost first). Comp_For: a = the target Name, b = iterable expression, c = list ref of `if` conditions (checked in condition
  context), d = symbol id of the loop variable: a symbol of kind Sym_Kind.Comp_Var (NOT a Local; fresh per comprehension, local to it, its
  `func` = the enclosing function node or 0), type = element type of the iterable (below). The target Name node has b = that symbol and
  its type. Scoping and order are Python's: the iterable of clause 1 is evaluated before the variable exists (an outer variable of the same
  name is read there), the iterable of clause i>1, the conditions of clause i and the element see the variables of clauses <= i.
  A comprehension variable never touches an enclosing variable of the same name. The element is converted to Value.
  An iterable that is a Call with builtin == .Range is a range loop (arguments int; no value is built).

ITERATION (For.b, Comp_For.b, and the sole argument of list/tuple/sum/min/max). The iterable may be: a Call with builtin .Range (as in
  milestone 1: its type is TY_INVALID, the emitter never evaluates it as a value; loop var type int), or any expression of type Str (target
  type str: code points), List / Tuple / Dict (keys) / Value (including dict views): target element type Value. Iterating anything else is
  a compile error `'int' object is not iterable`. The `for` target is an ordinary variable (joins with its other assignments; the emitter
  converts element type -> target type). For loops over a List are live (items appended during iteration are seen); Dict iteration
  raises RuntimeError when the size changes: both are runtime behaviours.

CALLS. Call.a = callee node. For a user function or builtin it is a Name as in milestone 1. A method call has an Attribute callee:
  `Call.d` = u32(Method) (never 0 for a method call, 0 otherwise); `Call.builtin` = .None; the receiver is `nodes[callee].a` with its
  own type; the callee Attribute node itself is never an expression value (type TY_INVALID). Methods: List.append(x) -> None (Method.List_Append,
  the argument converts to Value); Dict.keys() / values() / items() -> TY_VALUE (a view; Method.Dict_*); Str.upper() / lower() -> str;
  a Value receiver with one of these six names -> TY_VALUE (Method.Value_Method: rt_val_call_method(recv, name, args, nargs), the name is
  the Attribute's `b`; the result of `append` is a Value holding None). Every other method name or receiver type is a compile error
  `unsupported method '<name>' ...`. Keyword arguments are rejected. Calling the result of an expression, a variable or a subscript
  is a compile error (item 5).
  Builtin call result types (Call.builtin): Len -> int (arg Str, List, Dict, Tuple or Value); Repr -> str (any arg); Str -> str and
  Bool -> bool (any arg, as before); Ord -> int (arg str or Value); Chr -> str (arg int-like or Value); List / Tuple (0 or 1 argument) ->
  List / Tuple, the argument being an iterable as in ITERATION (a range call is allowed there); Sum (exactly 1 argument, an iterable) ->
  Value; Min / Max with ONE argument (an iterable, ITERATION rules; str -> str, else Value) or with >= 2 arguments as in milestone 1
  (Value and container arguments are compile errors there); Abs / Int / Float of a Value or a container are compile errors; Print as
  before (any argument types). Isinstance -> bool, see below. Type: never an expression value, see below. Range: as before.
  isinstance(x, T): exactly 2 arguments; T is a Name of int / float / bool / str / list / dict / tuple, or a Tuple_Display of such names.
  `Call.d` = the kind mask (ISA_* bits; ISA_INT is set for `int`; a Value that holds a bool matches ISA_INT as well as ISA_BOOL, as in
  Python); the T nodes are never evaluated (the emitter ignores nodes[args[1]]). `Call.e` = 1: the answer is the constant True,
  2: the constant False (static type of x is plain: x is still evaluated once for its side effects), 0: test at run time (x is Value or a
  Num with a mask of more than one tag: rt_val_isinstance_kind). Constants are decided for x of static type int (ISA_INT), bool (ISA_BOOL
  or ISA_INT), float, str, None, List, Dict, Tuple.
  type(x).__name__: the node is Attribute(a = Call(builtin .Type, one argument x), b = `__name__`, c = k) with type str; the Call node has
  type TY_TYPE_OBJ and must not be emitted; k != 0 is the interned constant name ('int', 'float', 'bool', 'str', 'NoneType', 'list',
  'dict', 'tuple') for a plain static type of x; k == 0: the type is only known at run time (x is Value or Num): rt_val_type_name(x).
  x is evaluated exactly once in both cases. Any other use of `type(...)` or any other attribute access is a compile error.

FUNCTIONS. Func types are as in milestone 1, with parameter / return types any declared type (List, Dict, Tuple, Value, ...). A function whose
  return type is Value may fall off the end of its body: it then returns None (the emitter ends such a body with `return rt_val_none();`).
  A bare `return` in a function whose return type is Value also returns None.
  Every other non-None function still returns on all paths. Parameters must be annotated and may not have defaults (this round).

RANGE ARGUMENTS. The arguments of a range call (For.b, Comp_For.b, argument of list/tuple/sum/min/max) have type int, Value, or a Num
  whose mask has no float tag (convert to int: unbox a Value with the checked unboxer, rt_num_to_int for a Num); bool and float stay
  compile errors. The emitter converts every argument to an rt_pint (an int of any size) and passes them to rt_rng_open (a loop) or rt_val_rangep / rt_range_iterp.

ACCEPTED BUT NOT EXACT (reported as known gaps): `x % y` with a Value left operand that holds a str is printf-style formatting in CPython
  and a run-time TypeError in canopy; `a += b` / `a *= b` on Value or List targets needs the in-place protocol (see DYNAMIC OPERATORS).

IMPORTS. `from typing import Union, Optional` (one or both names, at module level, no alias, no star) is accepted; the Import_From node
  needs no code. The plain statement `import sys` at module level is accepted as well (SYS.ARGV, ck_sys_attr). Every other Import / Import_From
  is a compile error. Union / Optional are valid only inside annotations.

STATEMENTS. Assign / Aug_Assign targets are Name or Subscript (Attribute targets are compile errors in this round). Expr_Stmt: any
  expression. For: see ITERATION. Del, Import_From: above. Class_Def, Lambda: compile errors in this round (item 2 / 5).

=====================================================================================================================
End of the milestone-2 section; the milestone-1 text follows.
=====================================================================================================================

The checker runs its passes repeatedly until the set of `Num` slots stops growing (see NUM). Everything below
describes the final, consistent state; all node fields are overwritten by every round.

SYMBOLS (`symbols[]`, `Symbol.type` is always a real type for every symbol a node refers to)
  * Builtin: print len abs min max int float str bool range (`Symbol.builtin` says which) and `__name__`.
    `__name__` is the Builtin symbol whose `builtin == .None` and whose name is `Name_Id.Dunder_Name`; its type
    is str and the emitter writes it as RT_STR("__main__") (a read of it is the only way it reaches the emitter).
  * Func: one per module-level `def`; `node` = its Func_Def node, `type` = its Func type.
  * Global: every module-level variable (created at its first assignment or annotation); type fixed forever.
  * Local / Param: `func` = owning Func_Def node. EVERY name assigned anywhere in a function body (assignment,
    chained assignment, annotated assignment, augmented assignment, `for` target) has exactly one Local symbol;
    the emitter declares one C local per Local/Param symbol of the function (find them by
    `symbols[i].func == fn node`), zero initialised.
  * Variables may have type None (`x = f()` where f returns None, `x: None = None`).
  * `Symbol.needs_set_flag` is true when some read of the variable is Maybe_Unbound (see UNBOUND): the emitter
    keeps a `py_<name>_set` flag for exactly these symbols.

NAME NODES: `Name.b` = symbol id and `Name.type` = the symbol's type, for reads AND for assignment targets
  (Assign.a and its further targets in Assign.c, Ann_Assign.a, Aug_Assign.a, For.a). A Name that is the callee of a user call has b = the
  Func symbol and type = the Func type; the callee Name of a builtin call has b = the Builtin symbol and type
  TY_INVALID. Annotation nodes (Ann_Assign.b, Func_Def parameter annotations and `d`) have `type` = the denoted
  type (TY_FLOAT stays TY_FLOAT there even when the slot became Num); the emitter never needs to emit them.

UNBOUND (definite assignment). A read of a Local/Param/Global (module level) that is definitely assigned has no flag.
  A read that is not definitely assigned but may be assigned (a branch, a loop variable after its loop, a name
  assigned later in the same loop) gets `Node_Flag.Maybe_Unbound` on its Name node (also on an Aug_Assign
  target) and `needs_set_flag` on the symbol; the emitter checks the run-time "set" flag there and raises
  UnboundLocalError / NameError. A read that no assignment can precede is a compile error. A function body
  reading a module variable never gets the flag: the execution-order rule below guarantees it is assigned.

CALLS: `Call.builtin` = Builtin.None for a user function, the builtin otherwise. `Call.type` = result type.
  * User call: callee is a Func symbol, no keywords, same number of arguments as parameters. Every argument
    type equals the parameter type, EXCEPT that a value whose tags are covered by a Num parameter's tag set goes
    there (wrap it: rt_num_int / rt_num_float / rt_num_bool). Result = the declared return type (a Num type
    when the return slot grew, see NUM).
  * print(...): any number of arguments of any type (None included, Num included). Keywords only `sep` / `end`,
    each at most once; the value is a str-typed expression or the literal None (a None_Lit node of type None:
    use the default). Result type None.
  * len(str) -> int.  abs(x) -> the tags of x with bool mapped to int.  min/max(>= 2 args): all the
    SAME type among bool/int/float/str/Num, or any mix of bool/int/float/Num (result: the Num type holding the union
    of the tags; wrap every operand that is not itself that type). int(x) with x in int|bool|float|Num or a str
    LITERAL (Str_Lit node, ASCII only) -> int; `int(x, base)` is rejected.
    float(x) with x in int|bool|float|Num or a str literal -> float.  str(x) with any x (None too) -> str.
    bool(x) with any x (None too) -> bool. Exactly one argument for len/abs/int/float/str/bool; no keywords for any
    builtin except print.
  * range(...) appears ONLY as `For.b`: 1 to 3 arguments, each of type exactly int, no keywords. That Call node
    has `builtin == .Range` and `type == TY_INVALID`; it is not an expression the emitter evaluates as a value.

NUM and tag sets (docs/DESIGN.md "Float slots holding an int" and "tag sets"). A value of type Num (C type rt_num)
  carries a set of tags in `types[t].a` (bit mask NUM_INT 1, NUM_FLOAT 2, NUM_BOOL 4; `ck_mask` reads it, 0 in the
  generic TY_NUM entry means {int, float}; a mask with one bit is the plain type, never a Num). A slot declared
  `int` may hold {int, bool}, one declared `float` {float, int, bool}, one declared `bool` only bool. The checker
  gives such a slot (annotated variable, parameter, return) exactly the tags that can reach it (fixpoint over rounds):
  when the tags stay the declared one, the slot keeps its plain C type, otherwise `Symbol.type`, the Func type and
  every use of the slot say the Num type with that mask. A value is NEVER stored into a slot that lacks one of its
  tags (the slot grows instead); a float never goes into an int/bool slot, an int never into a bool slot (error).
  An unannotated variable keeps the exact type of its first assignment; if that is a Num type, later values must
  have only tags of its mask. Expression types are masks too (type_num(mask)):
  Add Sub Mul Floor_Div Mod Pow: FLOAT in the result when an operand may be a float, INT when both operands may be int
  or bool; Div: float; Neg Pos abs: bool -> int. The result can be a plain type although an operand is a Num
  (`Num{int,bool} + 1` is int): the emitter then computes with rt_num_* and converts the result back
  (rt_num_to_int / rt_num_to_float, exact because the result tag is known). Where a value of type int, float or bool is
  stored in / passed to / returned from / combined with a Num-typed thing, the emitter wraps it: rt_num_int,
  rt_num_float, rt_num_bool. Stores: Assign/Ann_Assign targets (also the chained ones), call arguments, Return values,
  Aug_Assign results (`Aug_Assign.type` may be int, float or bool while the target is a Num, or int while the
  target is a bool-tagged int: `i: int = True; i += 1`), if-expression branches, and/or operands, min/max arguments.
  min/max/and/or/if-expression return an operand unchanged (its tag survives). Comparisons with Num operands compare
  numerically (rt_num_cmp), truthiness is rt_num_truthy, printing and str() show True/False for a bool tag.

CONDITION CONTEXTS and the Cond flag. A condition context is: If.a, While.a, Assert.a, the operand of `not`,
  If_Exp.a, and the operands of a Bool_Op that is itself in a condition context. `.Cond` is set ONLY on
  Bool_Op nodes in a condition context; such a node has type bool and only truthiness is computed (its operands
  may have any types, incl. None, and are tested by truthiness of their own type; right operand only when
  needed). Every other expression in a condition context keeps its real type: the emitter converts it to a
  truth value by type (int/float != 0 with NaN true, str non-empty, bool itself, None false, Num rt_num_truthy).
  A Bool_Op WITHOUT .Cond is in a value context: both operands have the same type (never None), or are any mix of
  bool/int/float/Num (then the node is the Num type holding the union of the tags and the operands are wrapped); that
  is its type; it evaluates to one of the operands (`x or y` returns x when x is truthy, `x and y` returns x when falsy).
  Operands of a value-context Bool_Op are themselves value context (so nested ones have no .Cond).

OPERATORS
  * Binary: operand nodes keep their own types; the emitter converts. Add/Sub/Mul/Floor_Div/Mod: see the masks in
    NUM (float if an operand may be float, int if both may be int/bool). Div: float (always). Pow: when the result
    has no float tag (both operands only int/bool) the exponent must be provably >= 0 (a non-negative int literal,
    brackets allowed, or a bool-typed expression, or a `for` range variable whose values are provably >= 0 and which
    the body never reassigns (CK_POW_RANGE_VAR_NONNEG), or a len()/abs() call, or a sum/product/floor quotient of
    such proofs, or `x % <positive int literal>` (CK_POW_EXTENDED_NONNEG); unary plus is not a literal) and the result is int. An int-typed Num exponent
    (`a: int = True; 3 ** a`, mask {int,bool}) stays under this rule and is rejected. When a
    float tag is possible (a float/Num operand) the base must be a non-negative numeric literal or the exponent a
    constant whole number (one int literal or integral float literal, with at most ONE unary minus in the source:
    `x ** -1`, `x ** -(2.0)`, `x ** ((-1))`; no folding, `x ** --2.0`, `x ** - -2`, `x ** +2`, `x ** (1 + 1)` are
    not constants); `3 ** f` (a non-negative int/float literal base, f a Num whose mask may hold float, int, bool) is
    accepted: the emitter wraps the literal base (rt_num_int(3)) and calls rt_num_pow; `(-3) ** f` is rejected. The result
    is the Num type of the mask ck_arith_mask gives (plain float when no int pair is possible, so `3 ** f` is the Num
    {int,float} when f can hold a bool/int and may be negative at run time); the runtime (rt_num_pow) decides by tags: a
    negative int exponent gives a float (so `f ** -1` with f a float slot holding an int is accepted, and `3 ** f` too).
    Shl, Shr: both operands bool/int-only types -> int. Bit_And, Bit_Or, Bit_Xor: bool when both are bool, int when
    one is an int, Num{int,bool} types give the union (`Num{int,bool} & bool` is Num{int,bool}). Any operand whose
    mask has the float tag (or is not numeric) is rejected for these.
    str: Add (both str) -> str; Mul with (str, int) or (int, str) -> str; the int operand is exactly int-typed.
  * Compare: type bool. A Compare node is a chain `a op0 b op1 c ...`; every link (left operand, op, right operand)
    must be a supported form, each operand is evaluated once, left to right, stopping at the first false link.
    Eq..Ge: both operands numeric (bool/int/float/Num, mixed freely) or both str. Eq/Ne are also accepted when
    one operand has type None (constant result: equal only when both are None; the operands are still evaluated;
    Lt/Le/Gt/Ge with None are rejected). In / Not_In: both operands str (substring test).
    Is / Is_Not: one of the two operand NODES (either side) is a None_Lit node; the other has any type; the
    result is the constant `the other operand's type is None` (inverted for Is_Not), but it must still be
    evaluated once. An operand shared by two links of a chain is the right operand of the first and the left of the
    next.
  * Unary: Neg/Pos: the tags of the operand with bool mapped to int (bool|int -> int, float -> float, Num -> Num);
    Not -> bool (operand in condition context); Invert on a bool/int or a Num whose mask has no float tag -> int
    (CPython only warns on stderr for ~bool; a float or a Num with a float tag is rejected).
  * Aug_Assign: `type` = type of the binary result; the checker guarantees it can be stored in the target
    (equal to the target type, or int/float into a Num target).
  * Assign: the value is evaluated once and stored into the first target Assign.a, then into each target of the list
    Assign.c (0 = none) in order; the slot rule below applies to every target.
  * Assign / Ann_Assign / Return / call arguments: the value type is EXACTLY the slot type, except values whose
    tags are all in a Num slot's mask (wrap).

FUNCTIONS: Func_Def.e = its Func symbol, Func_Def.type = its Func type (`types[t].a` = return type,
  `list_get(types[t].b)` = parameter types); every parameter triple's third word = its Param symbol id.
  A function with return type None may contain bare `return`, `return None`, or `return f()` where f returns
  None. Every other function returns a value of its return type on every reachable path (the end of the body is
  unreachable), so the emitter may end such a body with rt_unreachable().
  Statements after a `return`/`break`/`continue` or after a `while True:` without `break` are still checked
  and present in the AST (dead code); emit them normally.

STATEMENT FORMS the emitter sees: Expr_Stmt (any expression, value type None allowed), Assign, Ann_Assign (the
  value may be absent: it only declares), Aug_Assign, If, While, For (iterable = range call, target an
  int-typed Name (or a Num one: wrap) that the body may reassign), Break/Continue (always inside a loop), Pass,
  Return (only inside functions), Assert (message any type, evaluated only on failure; non-str messages go
  through str()), Func_Def (only at the top level of the module; at module level it needs no code).

MODULE LEVEL: a call of a user function at module level is accepted only if the callee and everything it can
  reach are already defined and every module variable they read is definitely assigned at that point, so
  emitting module statements in order inside main() is correct.
*/

import "core:math"
import "core:fmt"
import "core:slice"
import "core:strings"
/*
Checker output contract: instances and function values (milestone 2, round 2: items 4 and 5)
=====================================================================================================================
This block adds to the milestone-2 contract above and overrides it where they differ ("Parameters must be annotated and may not
have defaults" and "Func types are as in milestone 1" no longer hold; calling a variable / a Value is accepted).

1. PARAMETERS, DEFAULTS, RETURN TYPES
   * A parameter may have no annotation. A parameter may have a default: an int / float / str / bool / None literal, optionally
     negated (Unary Neg / Pos of an Int_Lit or Float_Lit); anything else is a compile error "default parameter values must be
     constants". The default node keeps its own type (TY_INT ... TY_NONE); an annotated parameter's default must fit the
     declared type (same rule as an argument). The parser guarantees that no parameter without a default follows one with a default.
     `param_split(word)` of a parameter's middle word gives (annotation node or 0, default node or 0).
   * A function is GENERIC when at least one parameter has no annotation. Every other module-level function is NON-GENERIC.
   * A return annotation is optional. Without one the return type is INFERRED: the join (ck_vjoin: equal -> that type, two
     numeric masks -> the Num of the union, anything else -> TY_VALUE) of every `return e` (type of e), every bare `return`
     (None) and, when the end of the body is reachable, None. A function that never returns a value normally gets None.
     Recursive calls inside the function use the current estimate; the checker rounds iterate to a fixpoint.

2. THE TABLES (package-level variables of src/checker.odin; valid after `check()` returned and describe its final round)
     ck_tmpls: [dynamic]Func_Template   one per module-level `def` (source order) followed by one per Lambda node (discovery order)
     ck_insts: [dynamic]Func_Instance   every instance ever created; the emitter emits exactly those with `used == true`, in
                                        index order (declare all prototypes first, then the bodies)
   Func_Template (a function as written in the source):
     node        Func_Def node of the def. For a lambda: a Func_Def node made by the checker (a = interned "<lambda>", b = the
                 Lambda's parameter list, c = list of one Return node whose value is the lambda body).
     name        interned name ("<lambda>" for a lambda), lambda_node = the Lambda node (0 for a def)
     generic     see 1. A lambda is never generic: its parameters are all Value (it has one instance).
     slot        the def's name is a SLOT (see 4); slot_sym = the Global symbol of that name (type TY_VALUE)
     escapes     the function is used as a value anywhere (a Name read of the function, a Lambda, or a slot def): the emitter
                 must emit an `rt_func` record and a thunk for it. dyn_inst = index in ck_insts of the instance the thunk calls.
   Func_Instance (one C function):
     tmpl        index in ck_tmpls;  node = the Func_Def node to emit: the original node of a NON-GENERIC function and of a
                 lambda, a DEEP COPY (appended to nodes) of the def for every instance of a generic function. Func_Def.e of
                 `node` is the instance's symbol, Func_Def.type its Func type; the parameter triples of `node` carry the Param
                 symbols (third word); Locals / Comp_Vars of the body have `func == node`.
     sym         the Func symbol (Sym_Kind.Func, node = `node`, type = Func type: types[t].a = return type, list_get(types[t].b)
                 = parameter types). Parameter C types come from that Func type, NOT from the annotations.
     used        emitted (reachable in the final round); dyn = this is the instance a thunk calls (all-Value for a generic
                 function, the unique instance otherwise)
     cname       the complete C identifier of the function (`py_price`, `py_add__2`, `py_price__def1`, `py_lambda_0`); the
                 emitter never builds names itself. Rule: instances of one template that are `used` are numbered 0, 1, 2 ... in
                 creation order; number 0 is `py_<base>`, number k > 0 is `py_<base>__<k>`; <base> is the def name, or
                 `<name>__def<j>` (j = 0-based index of the def among the defs of that name) when the name is a slot, or
                 `lambda_<m>` for the m-th lambda. Names that would collide with another cname or with `py_<global>` /
                 `py_<global>_set` of a Global symbol get trailing underscores. A thunk is named `<cname>__thunk`, its
                 rt_func record `<cname>__fn` (suggestion only; the checker does not care).
   Helpers: ck_inst_of_sym(sym) -> int (index in ck_insts, -1 if sym is not an instance symbol of the final round),
   ck_tmpl_of_def(node) -> int (index in ck_tmpls of a module-level Func_Def node, -1 otherwise).
   Generic Func_Def nodes of the source (the originals) are NEVER checked as bodies, never emitted; take bodies from ck_insts.
   The original Func_Def of a generic function has `e` = a template symbol: ignore it.

3. INSTANCES
   * An instance is (template, types of the UNANNOTATED parameters). Annotated parameters keep their declared types (with the
     milestone-1 Num growth, per instance). A call `f(a1 .. an)` to a module-level function that is bound exactly once looks up
     (or creates) the instance whose unannotated parameter i has the static type of the argument i; a missing argument (default)
     has the type of its constant default. An argument whose type is not one of the stable types (a Func / Instance type created
     per round) counts as TY_VALUE. At most 32 instances per template are created for distinct keys; further keys use the
     all-Value instance (`dyn` instance), which also serves dynamic calls. The Func type of an instance is created per round.
   * The type of an unannotated parameter inside the instance is the join of the argument type and every value the body assigns to
     the parameter (so the parameter may be wider than the key): the call converts the argument to the parameter type given by the
     instance's Func type (box / Num wrap), exactly as for annotated parameters.
   * Call.a is a Name whose `b` is the INSTANCE symbol (kind Func) and whose `type` is that symbol's Func type; Call.d == 0,
     Call.builtin == .None, Call.type = the return type of the instance. The arguments are `Call.b`; if there are fewer arguments
     than parameters the missing ones take the default of the parameter in `Func_Def(instance.node)`: convert the default node
     (a constant; evaluate it as an expression, it has a type) to the parameter type. Keyword arguments to user functions stay a
     compile error. A wrong number of arguments is a compile error.
   * Fully annotated (non-generic) functions have exactly one instance, symbol / node / name exactly as in milestone 1 (cname
     `py_<name>` unless the name is a slot).
   * Only instances requested in the final round have `used == true`: those called from module-level code, from the bodies of
     used instances and of every non-generic function, and the dyn instances of escaping templates.

4. FUNCTION VALUES AND SLOTS
   * A Name read whose symbol is a module-level function (symbols[Name.b].kind == .Func, in expression position, i.e. not as a
     Call callee) is a FUNCTION VALUE: Name.type = TY_VALUE, Name.b = the symbol of the template's dyn instance. The emitter
     boxes the template's rt_func record: `rt_val_func(&<record>)` (runtime tag RT_T_FUNC). Its type is TY_VALUE, never a new kind.
   * `Lambda` (expression): type TY_VALUE, a function value like the above; Lambda.c = symbol of its instance. It is compiled as an
     anonymous module-level function (one instance, all parameters Value, return type inferred). Free names of a lambda body
     must be module-level names or builtins; otherwise "closures are not supported". Evaluating the lambda has no effects.
   * A module-level name is a SLOT when it has at least one `def` and is bound at least twice at module level (two defs, a def
     and an assignment, `f = g` with a def of f, ...), or when `globals()[...] = v` may replace it (ck_slot_forced_all /
     ck_slot_forced[name]). A slot name has ONE Global symbol (kind Global, type TY_VALUE, the C variable `py_<name>` the emitter
     already declares for Globals); `ck_globals[name]` is that symbol. Each `def` of a slot name is a Func_Def STATEMENT that
     assigns the global: the emitter generates `py_<name> = <function value of the template>` at the position of the def
     (the flow analysis already treats it as an assignment). Func_Def.e of such a def = the dyn instance symbol of its template.
     All other defs generate no statement code. A name bound exactly once (a single def, no other binding) is not a slot: its
     calls are direct (section 3) and its uses as a value are function values.
   * CALLS THROUGH VALUES. A Call whose callee is not a user-function name nor a builtin name nor a method is a DYNAMIC call:
     Call.d = u32(Method.Call_Value), Call.builtin = .None; the callee node is any expression of type TY_VALUE (a Name of a
     Global / Local / Param variable or slot, a Subscript, a Call, a Lambda, ...) evaluated FIRST, then the arguments left to right,
     each converted to Value (box); the emitter calls `rt_val_call(callee, args, nargs)` and the result is a Value (Call.type =
     TY_VALUE). A callee whose static type is not Value is a compile error (or an Rt_Error in a specialised copy).
   * The thunk of a template (needed when `escapes`): `rt_val <cname of dyn inst>__thunk(rt_val *args, int64_t nargs)` unboxes
     args[i] to the parameter type of the dyn instance (checked unboxers for plain types, none for Value / Num), calls the instance
     and boxes the result. The argument count (and the defaults of missing arguments) is handled by the runtime from the rt_func
     record: nparams, ndefaults and the default values (constants: the default nodes of the template's Func_Def, last
     ndefaults parameters). In the record the name is the def's name ("<lambda>" for a lambda).

5. EXECUTION ORDER (milestone-1 rule, extended). A module-level call of a function runs its body at that point: every module
   variable that the body (and everything it calls) reads must be definitely assigned there, and the functions must be defined
   earlier. A DYNAMIC call (section 4) may reach any function that escapes and was defined / created earlier in the file: the
   check treats it as a call of all of them. Violations are compile errors with the milestone-1 messages.

6. P2: ILL-TYPED OPERATIONS IN SPECIALISED COPIES. Inside an instance of a generic function (and in a lambda) an operation whose
   static operand types are impossible (`"a" + 1`, `x[0]` with x int, `x.append(1)` with x str, `len(5)`, calling an int, ...)
   is NOT a compile error: the checker gives the node type TY_VALUE, sets `Node_Flag.Rt_Error` and records
   `ck_rt_errors[node] = Ck_Rt_Error{kind, message}` (kind "TypeError" or "AttributeError", message is CPython's text). The
   emitter compiles such a node as: evaluate the operands of the node as for the normal form, left to right (a Binary / Compare
   evaluates both operands, a Subscript the object and the index, a method call the receiver and the arguments, a store target the
   object and the index, ...) and then `rt_fail(kind, message)`; the (never used) result is the Value None. In ordinary
   (non-generic) code the same situations stay compile errors. The checker also drops a branch it knows to be dead in a
   specialised copy: when the condition of an `if` / `elif` is `isinstance(x, T)` (or `not isinstance(x, T)`) whose answer is a
   constant (Call.e != 0), the dead branch is replaced by the empty list in the copy (the emitter needs no code for that).

7. KNOWN GAPS: keyword arguments to user functions; calls with a wrong number of arguments are compile errors (CPython: TypeError
   at run time); an unannotated parameter whose argument types differ per call site instantiates a copy per combination (at most
   32 + the all-Value one); a function that is never called and never used as a value is never checked (CPython does not run
   it either); closures; default values that are not simple constants.

8. DECISIONS MADE WHILE IMPLEMENTING (these refine the sections above)
   * Rt_Error nodes. The flag is on an EXPRESSION node (type TY_VALUE) or on a STATEMENT node: an Assign / Aug_Assign / Del whose
     store, augmented or delete target is ill-typed, a `for` whose iterable is not iterable. A flagged List_Comp / Gen_Exp means
     its iterable is not iterable (evaluate the outermost iterable, then fail). For a statement: evaluate the expressions of the
     statement that precede the failing operation in source order (the value of an Assign, the object and index of the target),
     then fail; the body of a flagged `for` never runs. A flagged method Call: evaluate the receiver, then the arguments, then fail.
   * Errors that stay compile errors in specialised copies (the program is fine in CPython and the compiler does not support it):
     the `**` exponent rules, `%` formatting of a str, `int(s)` / `float(s)` of a non-literal str, `min` / `max` of containers,
     `range(bool / float)`, unsupported method names, keyword arguments, and every other `fatal`. Only the checks that CPython also
     fails (operand types, subscripting, iterating, calling, `len`, `abs`, `ord`, `chr` of an impossible type, ordering
     comparisons, a method that exists for other types) become Rt_Error.
   * `==` / `!=` in a specialised copy between two plain types that Python can compare but this compiler cannot (a str against
     int / float / bool / Num) is NOT an error: the answer is the constant False (`==`) / True (`!=`), after both operands were
     evaluated. The emitter must produce that constant (or box both and call rt_val_eq / rt_val_ne). Ordinary code keeps the
     milestone-1 compile error for it.
   * Template symbols. For a generic function that is not a slot, `ck_globals[name]` is a TEMPLATE symbol (kind Func, type
     TY_INVALID, node = the original def). It never reaches the emitter: every Name that refers to a function is rewritten to an
     instance symbol (a callee: the instance for the argument types; a value: the dyn instance). The Func_Def.e of an original
     generic def is the template symbol; ignore it.
   * Dead branches are only dropped for `if isinstance(...)` / `if not isinstance(...)` conditions whose answer the static types
     decide (Call.e != 0), in specialised copies. The `if` node of the copy then has an empty list for the dead branch (the lists
     are restored from ck_if_orig whenever the node is checked again). A local that only pruned code assigns gets type TY_VALUE.
   * A function value has type TY_VALUE, not a new kind. A Call whose callee Name resolves to a Global, Local, Param or Comp_Var
     symbol is dynamic (Method.Call_Value). A function name that is a slot is a Global, so its calls are dynamic too.
   * `ck_slot_forced` / `ck_slot_forced_all` are read at the start of every round (ck_classify_slots); the classes part sets them
     when it finds `globals()[...] = v`. A change of them must set ck_changed.
   * Messages that no longer exist: "untyped parameters are not supported yet", "default parameter values are not supported yet",
     "missing return annotation on function", "function '%s' is already defined: redefinition is not supported", "the function '%s'
     cannot be used as a value", "'%s' is a variable, not a function", "calling the result of an expression is not supported yet",
     "lambda is not supported yet", "cannot assign to '%s': it is already defined as a function".
*/

// A function as written in the source (see the contract block above).
Func_Template :: struct {
	node:        u32, // Func_Def node (for a lambda: the node the checker made)
	name:        u32, // interned
	lambda_node: u32, // the Lambda node, 0 for a def
	generic:     bool, // some parameter has no annotation
	slot:        bool, // the name is bound more than once (or may be replaced through globals())
	slot_sym:    u32, // Global symbol of the slot name (this round), 0 when not a slot
	escapes:     bool, // used as a value (this round): rt_func record and thunk needed
	dyn_inst:    int, // index in ck_insts of the instance the thunk calls, -1 when none
	mono_inst:   int, // index in ck_insts of the single non-generic instance, -1 when none
	sym:         u32, // the symbol ck_globals gives the name (template symbol, or the only instance symbol), this round
	inst_count:  int, // number of instances created for this template
	top_pos:     u32, // position of the module-level statement that holds the def / lambda (execution-order rule)
	top_order:   int, // precomputed ck_order_pos(top_pos)
	def_index:   int, // index of the def among the defs of the same name; lambda index for a lambda
	esc:         [dynamic]Ck_Esc, // where the function is made a value (a read of its name, a lambda, a def of a slot name) (this round)
}

// One C function (see the contract block above).
Func_Instance :: struct {
	tmpl:    int,
	node:    u32, // Func_Def node to emit
	key:     []Type_Id, // type of every parameter position that has no annotation (0 for the annotated positions)
	ret:     Type_Id, // inferred return type estimate (TY_INVALID: not known yet); unused for a declared return type
	inferred: bool, // the return type is inferred (no return annotation)
	dyn:     bool, // the instance a thunk calls
	sym:     u32, // Func symbol, this round
	used:    bool, // requested in this round
	cname:   string,
}

// Recorded for a node with Node_Flag.Rt_Error (see the contract block above).
Ck_Rt_Error :: struct {
	kind:    string, // "TypeError" or "AttributeError"
	message: string,
}

ck_tmpls:     [dynamic]Func_Template
ck_insts:     [dynamic]Func_Instance
ck_rt_errors: map[u32]Ck_Rt_Error
// Names that globals()[...] = v may replace (a constant key: that name; a computed key: all of them). Set by the analysis.
ck_slot_forced_all: bool
ck_slot_forced:     map[u32]bool

// ---------------------------------------------------------------------------
// Specialisation (item 4) and function values (item 5): the template / instance tables
// ---------------------------------------------------------------------------

CK_MAX_INSTANCES :: 32

ck_tmpl_of_node:    map[u32]int // persistent: Func_Def node (a def, a copy of it, or the node made for a lambda) -> template
ck_lambda_tmpl:     map[u32]int // persistent: Lambda node -> template
ck_tmpl_lambda_count: int // persistent: number of lambda templates created
ck_tmpl_name_counts:  map[u32]int // persistent: non-lambda template count per interned name
ck_inst_index:      map[string]int // persistent: instance key text -> index in ck_insts
ck_if_orig:         map[u32][2]u32 // persistent: `if` nodes of specialised copies whose dead branch was dropped -> original lists
ck_sym_tmpl:        map[u32]int // this round: function symbols (template symbols and instance symbols) -> template
ck_inst_of_sym_map: map[u32]int // this round: instance symbol -> instance
ck_slot_names:      map[u32]bool // this round: module-level names that are slots
ck_spec:            bool // the function being checked is a specialised copy or a lambda (P2)
ck_top_pos:         u32 // position of the module-level statement being checked, or of the def that holds the function being checked
ck_cur_stmt:        u32 // the statement being checked
ck_pending:         Ck_Rt_Error // an ill-typed operation of a specialised copy that is not attached to a node yet
ck_has_pending:     bool



// A new template for a def, or for the Func_Def node made for a Lambda.
ck_new_tmpl :: proc(node: u32, lambda_node: u32) -> int {
	nd := nodes[node]
	params := list_get(nd.b)
	generic := false
	for i in 0 ..< len(params) / 3 {
		annotation, _ := param_split(params[3 * i + 1])
		if annotation == 0 {
			generic = true
		}
	}
	index: int
	if lambda_node != 0 {
		index = ck_tmpl_lambda_count
		ck_tmpl_lambda_count += 1
	} else {
		index = ck_tmpl_name_counts[nd.a]
		ck_tmpl_name_counts[nd.a] = index + 1
	}
	ti := len(ck_tmpls)
	append(&ck_tmpls, Func_Template {
		node = node,
		name = nd.a,
		lambda_node = lambda_node,
		generic = generic && lambda_node == 0,
		top_pos = nd.pos,
		top_order = ck_order_pos(nd.pos),
		def_index = index,
		dyn_inst = -1,
		mono_inst = -1,
	})
	ck_tmpl_of_node[node] = ti
	if lambda_node != 0 {
		ck_lambda_tmpl[lambda_node] = ti
	}
	return ti
}

// ---- deep copy of a function definition (the instances of a generic function must not share nodes) ----

ck_copy_func :: proc(fn: u32) -> u32 {
	c := nodes[fn]
	c.b = ck_copy_params(c.b)
	c.c = ck_copy_list(c.c)
	c.d = ck_copy_node(c.d)
	c.e = 0
	c.type = TY_INVALID
	return node_add(c)
}

// A parameter list: `name, word, symbol` triples; the word is 0, an annotation or a Param_Default node.
ck_copy_params :: proc(ref: u32) -> u32 {
	words := list_get(ref)
	if len(words) == 0 {
		return 0
	}
	out := make([]u32, len(words), context.temp_allocator)
	for i := 0; i + 2 < len(words); i += 3 {
		out[i] = words[i]
		out[i + 1] = ck_copy_node(words[i + 1])
		out[i + 2] = 0
	}
	return list_add(out)
}

// A list of nodes.
ck_copy_list :: proc(ref: u32) -> u32 {
	words := list_get(ref)
	if len(words) == 0 {
		return 0
	}
	out := make([]u32, len(words), context.temp_allocator)
	for w, i in words {
		out[i] = ck_copy_node(w)
	}
	return list_add(out)
}

// A list of `word, node` pairs (the operators and operands of a Compare, the keywords of a Call).
ck_copy_pairs :: proc(ref: u32) -> u32 {
	words := list_get(ref)
	if len(words) == 0 {
		return 0
	}
	out := make([]u32, len(words), context.temp_allocator)
	for w, i in words {
		if i % 2 == 0 {
			out[i] = w
		} else {
			out[i] = ck_copy_node(w)
		}
	}
	return list_add(out)
}

ck_copy_node :: proc(n: u32) -> u32 {
	if n == 0 {
		return 0
	}
	c := nodes[n]
	c.type = TY_INVALID
	c.flags = c.flags & {.Global_Target, .Big_Lit, .Imag_Lit} // parser/closure flags that belong to the AST node stay in the copy
	#partial switch c.kind {
	case .Name:
		c.b = 0
	case .Unary, .Expr_Stmt, .Return, .Starred:
		c.a = ck_copy_node(c.a)
	case .Binary, .Bool_Op, .Aug_Assign, .Assert, .Subscript, .Param_Default, .Walrus:
		c.a = ck_copy_node(c.a)
		c.b = ck_copy_node(c.b)
	case .Compare:
		c.a = ck_copy_node(c.a)
		c.b = ck_copy_pairs(c.b)
	case .If_Exp, .Slice, .Ann_Assign:
		c.a = ck_copy_node(c.a)
		c.b = ck_copy_node(c.b)
		c.c = ck_copy_node(c.c)
	case .Call:
		c.a = ck_copy_node(c.a)
		c.b = ck_copy_list(c.b)
		c.c = ck_copy_pairs(c.c)
		c.d = 0
		c.e = 0
		c.builtin = .None
	case .Assign:
		c.a = ck_copy_node(c.a)
		c.b = ck_copy_node(c.b)
		c.c = ck_copy_list(c.c)
	case .If:
		c.a = ck_copy_node(c.a)
		c.b = ck_copy_list(c.b)
		c.c = ck_copy_list(c.c)
	case .While:
		c.a = ck_copy_node(c.a)
		c.b = ck_copy_list(c.b)
	case .For:
		c.a = ck_copy_node(c.a)
		c.b = ck_copy_node(c.b)
		c.c = ck_copy_list(c.c)
	case .Try:
		c.a = ck_copy_list(c.a)
		c.b = ck_copy_list(c.b)
		c.c = ck_copy_list(c.c)
		c.d = ck_copy_list(c.d)
	case .Except_Handler:
		c.a = ck_copy_node(c.a)
		c.c = ck_copy_list(c.c)
	case .Raise:
		c.a = ck_copy_node(c.a)
		c.b = ck_copy_node(c.b)
	case .List_Display, .Tuple_Display, .Dict_Display, .Set_Display, .Del:
		c.a = ck_copy_list(c.a)
	case .Attribute:
		c.a = ck_copy_node(c.a)
		c.c = 0
	case .Lambda:
		c.a = ck_copy_params(c.a)
		c.b = ck_copy_node(c.b)
		c.c = 0
	case .List_Comp, .Gen_Exp:
		c.a = ck_copy_node(c.a)
		c.b = ck_copy_list(c.b)
	case .Comp_For:
		c.a = ck_copy_node(c.a)
		c.b = ck_copy_node(c.b)
		c.c = ck_copy_list(c.c)
		c.d = 0
	}
	return node_add(c)
}

// ---- instances ----

// A key in which every parameter without an annotation has type `t` (0 for the annotated ones).
ck_filled_key :: proc(fnode: u32, t: Type_Id) -> []Type_Id {
	params := list_get(nodes[fnode].b)
	count := len(params) / 3
	key := make([]Type_Id, count, context.temp_allocator)
	for i in 0 ..< count {
		annotation, _ := param_split(params[3 * i + 1])
		if annotation == 0 {
			key[i] = t
		}
	}
	return key
}

ck_key_text :: proc(ti: int, key: []Type_Id) -> string {
	sb: strings.Builder
	strings.builder_init(&sb, 0, 16 + len(key) * 6, context.temp_allocator)
	strings.write_int(&sb, ti)
	for t in key {
		strings.write_byte(&sb, ',')
		strings.write_int(&sb, int(t))
	}
	return strings.to_string(sb)
}

// Does the key carry a TY_VALUE marker for a parameter that has an annotation (a mismatch copy)?
ck_key_has_annot_marker :: proc(fnode: u32, key: []Type_Id) -> bool {
	params := list_get(nodes[fnode].b)
	for i in 0 ..< len(key) {
		annotation, _ := param_split(params[3 * i + 1])
		if annotation != 0 && key[i] == TY_VALUE {
			return true
		}
	}
	return false
}

// The instance of template `ti` for the given key (see the contract): found or created, and active in this round.
ck_get_inst :: proc(ti: int, key: []Type_Id) -> int {
	text := ck_key_text(ti, key)
	idx, found := ck_inst_index[text]
	if !found {
		t := ck_tmpls[ti]
		if t.inst_count >= CK_MAX_INSTANCES {
			all := ck_filled_key(t.node, TY_VALUE)
			if ck_key_text(ti, all) != text {
				return ck_get_inst(ti, all)
			}
		}
		node := t.node
		if t.generic || ck_key_has_annot_marker(t.node, key) {
			node = ck_copy_func(t.node)
		}
		stored := make([]Type_Id, len(key))
		copy(stored, key)
		idx = len(ck_insts)
		append(&ck_insts, Func_Instance{tmpl = ti, node = node, key = stored, ret = TY_INVALID, inferred = nodes[t.node].d == 0})
		ck_tmpls[ti].inst_count += 1
		ck_inst_index[strings.clone(text)] = idx
		ck_tmpl_of_node[node] = ti
	}
	ck_activate(idx)
	return idx
}

// The instance a thunk calls: all unannotated parameters Value. Marks the template as escaping.
ck_tmpl_dyn_inst :: proc(ti: int) -> int {
	if ck_tmpls[ti].dyn_inst >= 0 {
		return ck_tmpls[ti].dyn_inst
	}
	idx := ck_get_inst(ti, ck_filled_key(ck_tmpls[ti].node, TY_VALUE))
	ck_insts[idx].dyn = true
	// A call through a function value has no static argument types: every annotated parameter
	// must hold a tagged Value, never a checked unbox that could differ from CPython.
	inst := ck_insts[idx]
	params := list_get(nodes[inst.node].b)
	ptypes := list_get(types[symbols[inst.sym].type].b)
	for i in 0 ..< len(ptypes) {
		annotation, _ := param_split(params[3 * i + 1])
		if annotation != 0 {
			pkey := ck_key(inst.node, params[3 * i])
			if !ck_value_params[pkey] {
				ck_value_params[pkey] = true
				ck_changed = true
			}
			ptypes[i] = TY_VALUE
		}
	}
	ck_tmpls[ti].dyn_inst = idx
	ck_tmpls[ti].escapes = true
	return idx
}

// The annotated numeric parameters (from index `first`) of a function or method that a dynamic call (a thunk) can reach
// hold every tag their annotation allows: CPython does not check annotations and a type checker accepts an int for a float
// parameter and a bool for an int parameter, so the argument of a call through a Value keeps its own tag (like a slot that
// a Value flows into: the Num growth).
ck_open_params :: proc(fnode: u32, fsym: u32, pallowed: []u32, first: int) {
	params := list_get(nodes[fnode].b)
	ptypes := list_get(types[symbols[fsym].type].b)
	for i in first ..< len(ptypes) {
		allowed := pallowed[i]
		if allowed == 0 || ck_mask(Type_Id(ptypes[i])) == allowed {
			continue
		}
		ck_slot_masks[ck_key(fnode, params[3 * i])] = allowed
		ptypes[i] = u32(type_num(allowed))
		ck_changed = true
	}
}

// The method `mi` can be reached by a dynamic call (by name through a Value receiver, or through getattr).
ck_open_method :: proc(mi: int) {
	if mi < len(ck_method_opened) && ck_method_opened[mi] {
		return
	}
	if mi >= len(ck_method_opened) {
		resize(&ck_method_opened, len(cmethods) + 1)
	}
	ck_method_opened[mi] = true
	m := cmethods[mi]
	ck_open_params(m.node, m.sym, ck_funcs[ck_func_of[m.sym]].pallowed[:], 1)
}

// Make the instance part of this round: its Func symbol and Func type, and an entry in ck_funcs (checked later in the round).
ck_activate :: proc(idx: int) {
	if ck_insts[idx].used {
		return
	}
	ck_insts[idx].used = true
	inst := ck_insts[idx]
	t := ck_tmpls[inst.tmpl]
	if inst.node != t.node {
		ck_check_params(inst.node)
	}
	node := nodes[inst.node]
	params := list_get(node.b)
	count := len(params) / 3
	ptypes := make([dynamic]Type_Id, 0, count, context.temp_allocator)
	pallowed := make([dynamic]u32, 0, count)
	forced_param := false
	for i in 0 ..< count {
		pname := params[3 * i]
		annotation, _ := param_split(params[3 * i + 1])
		if annotation != 0 {
			declared := ck_annotation(annotation)
			pkey := ck_key(inst.node, pname)
			forced := ck_value_params[pkey] || (i < len(inst.key) && inst.key[i] == TY_VALUE)
			if forced {
				append(&ptypes, TY_VALUE)
				append(&pallowed, 0)
				forced_param = true
			} else {
				append(&ptypes, ck_slot_type(declared, pkey))
				append(&pallowed, ck_allowed(declared))
			}
		} else {
			append(&ptypes, ck_vjoin(inst.key[i], ck_var_types[ck_key(inst.node, pname)]))
			append(&pallowed, 0)
		}
	}
	ret := inst.ret
	ret_allowed: u32
	if node.d != 0 {
		declared := ck_annotation(node.d)
		ret_allowed = ck_allowed(declared)
		ret = ck_slot_type(declared, ck_key(inst.node, 0))
		if ck_value_rets[ck_key(inst.node, 0)] {
			ret = TY_VALUE
			ret_allowed = 0
		} else if forced_param && declared != TY_NONE && declared != TY_VALUE {
			ret = TY_VALUE
			ret_allowed = 0
		}
	}
	ftype := type_func(ret, ptypes[:])
	sym := sym_add(Symbol{name = t.name, kind = .Func, type = ftype, node = inst.node})
	nodes[inst.node].e = sym
	nodes[inst.node].type = ftype
	ck_insts[idx].sym = sym
	ck_sym_tmpl[sym] = inst.tmpl
	ck_inst_of_sym_map[sym] = idx
	ck_func_of[sym] = len(ck_funcs)
	append(&ck_funcs, Ck_Func {
		node = inst.node,
		sym = sym,
		pallowed = pallowed,
		ret_allowed = ret_allowed,
		inst = idx,
		inferred = node.d == 0,
		spec = t.generic || t.lambda_node != 0 || inst.node != t.node,
		top_order = t.top_order if t.lambda_node != 0 else ck_order_pos(nodes[inst.node].pos),
	})
}
// A function of a CPython Lib module may name a parameter like a builtin (abc.py: `def __init__(self, callable)`, os.py: `def _add(str, fn)`) as
// long as the function never calls that name: a call `str(x)` would mean the builtin to this compiler and the parameter to CPython.
ck_lib_shadow_ok :: proc(fnode: u32, pname: u32) -> bool {
	nd := nodes[fnode]
	if !ld_pos_is_lib_or_tp(nd.pos) {
		return false
	}
	unit := unit_of_pos(nd.pos)
	if unit >= len(ld_modules) {
		return false
	}
	return true
}

// The checks of one parameter list and return annotation: reserved and duplicate names, annotations, constant defaults.
ck_check_params :: proc(fnode: u32) {
	nd := nodes[fnode]
	fname := intern_get(nd.a)
	params := list_get(nd.b)
	for i in 0 ..< len(params) / 3 {
		pname := params[3 * i]
		annotation, default_value := param_split(params[3 * i + 1])
		if !(ck_is_reserved(pname) && ck_lib_shadow_ok(fnode, pname)) {
			ck_check_reserved(pname, nd.pos, "declare parameter")
		}
		for j in 0 ..< i {
			if params[3 * j] == pname {
				fatal(nd.pos, "duplicate parameter '%s' in function '%s'", intern_get(pname), fname)
			}
		}
		declared := TY_INVALID
		if annotation != 0 {
			declared = ck_annotation(annotation)
		}
		if default_value != 0 {
			dt := ck_default_type(default_value, pname, fname)
			if declared != TY_INVALID && dt != TY_INVALID {
				if fits, _ := ck_slot_store(declared, dt, ck_allowed(declared)); !fits {
					// An annotation is a hint: a contradicting default widens the parameter to Value.
					dkey := ck_key(fnode, pname)
					if !ck_value_params[dkey] {
						ck_value_params[dkey] = true
						ck_changed = true
					}
				}
			}
		}
	}
	if nd.d != 0 {
		ck_annotation(nd.d)
	}
}

// The type of a parameter default, which must be a constant: an int / float / str / bool / None literal, optionally negated.
ck_default_type :: proc(d: u32, pname: u32, fname: string) -> Type_Id {
	nd := nodes[d]
	if nd.kind == .Name && name_is_hidden_default(nd.a) {
		return TY_INVALID // not a constant: the call site reads a hidden global (callbind_defaults.odin)
	}
	constant := false
	#partial switch nd.kind {
	case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit:
		constant = true
	case .Unary:
		inner := nodes[nd.a]
		constant = (nd.op == .Neg || nd.op == .Pos) && (inner.kind == .Int_Lit || inner.kind == .Float_Lit)
	}
	if !constant {
		fatal(nd.pos, "default parameter values must be constants (an int, float, str, bool or None literal, optionally negated): parameter '%s' of function '%s'", intern_get(pname), fname)
	}
	return ck_expr(d, false)
}

// ---- slots: module-level names bound more than once, one of them by a def ----

ck_count_target :: proc(target: u32, counts: ^map[u32]int) {
	if nodes[target].kind == .Name {
		counts^[nodes[target].a] += 1
	}
}

ck_count_bindings :: proc(ref: u32, counts: ^map[u32]int, defs: ^map[u32]int) {
	for stmt in list_get(ref) {
		nd := nodes[stmt]
		#partial switch nd.kind {
		case .Func_Def:
			counts^[nd.a] += 1
			defs^[nd.a] += 1
		case .Class_Def:
			counts^[nd.a] += 1
		case .Assign:
			ck_count_target(nd.a, counts)
			for extra_target in list_get(nd.c) {
				ck_count_target(extra_target, counts)
			}
		case .Ann_Assign, .Aug_Assign:
			ck_count_target(nd.a, counts)
		case .If:
			ck_count_bindings(nd.b, counts, defs)
			ck_count_bindings(nd.c, counts, defs)
		case .While:
			ck_count_bindings(nd.b, counts, defs)
		case .For:
			ck_count_target(nd.a, counts)
			ck_count_bindings(nd.c, counts, defs)
		case .Try:
			for blk in ck_try_blocks(nd) {
				ck_count_bindings(blk, counts, defs)
			}
		}
	}
}

// Cache of module-level binding counts & defs (invariant across checker rounds).
ck_base_bindings_ready: bool
ck_base_counts:         map[u32]int
ck_base_defs:           map[u32]int
ck_base_def_pos:        map[u32]u32
ck_lib_gt_nodes:        [dynamic]u32
ck_lib_gt_scanned:      int

ck_ensure_base_bindings :: proc() {
	if ck_base_bindings_ready {
		return
	}
	ck_base_counts = make(map[u32]int, 64)
	ck_base_defs = make(map[u32]int, 64)
	ck_base_def_pos = make(map[u32]u32, 64)
	ck_count_bindings(nodes[module_root].a, &ck_base_counts, &ck_base_defs)
	for i := 1; i < len(nodes); i += 1 {
		nd := nodes[i]
		if nd.kind == .Name && .Global_Target in nd.flags && ck_base_defs[nd.a] >= 1 {
			ck_base_counts[nd.a] += 1
		}
	}
	for stmt in list_get(nodes[module_root].a) {
		if nodes[stmt].kind == .Func_Def {
			ck_base_def_pos[nodes[stmt].a] = nodes[stmt].pos
		}
	}
	ck_base_bindings_ready = true
}

// Fills ck_slot_names: the names with a def that are bound at least twice, or that globals()[...] may replace.
ck_classify_slots :: proc() {
	clear(&ck_slot_names)
	ck_ensure_base_bindings()
	for name, def_count in ck_base_defs {
		eval_user := false
		if ck_eval_globals && !ck_has_prefix(intern_get(name), "__canopy_") {
			pos, has_pos := ck_base_def_pos[name]
			eval_user = has_pos && !(source_is_combined && ld_in_lib(path_at(pos)))
		}
		if def_count >= 1 && (ck_base_counts[name] >= 2 || ck_slot_forced_all || ck_slot_forced[name] || eval_user) {
			ck_slot_names[name] = true
		}
	}
}

// ---- the end of the rounds ----

// A function that never returns a value normally (only recursive returns) gets None. True when something changed.
ck_resolve_rets :: proc() -> bool {
	changed := false
	for i in 0 ..< len(ck_insts) {
		inst := &ck_insts[i]
		if inst.used && inst.inferred && inst.ret == TY_INVALID {
			inst.ret = TY_NONE
			changed = true
		}
	}
	return changed
}

// Gives every used instance its C name (see the contract).
ck_finalize :: proc() {
	taken := make(map[string]bool, 32, context.temp_allocator)
	for s in symbols {
		if s.kind == .Global {
			taken[fmt.tprintf("py_%s", intern_get(s.name))] = true
			taken[fmt.tprintf("py_%s_set", intern_get(s.name))] = true
		}
	}
	// Bucket used instances by template index in one O(N) pass instead of O(tmpls * insts).
	insts_by_tmpl := make([][dynamic]int, len(ck_tmpls), context.temp_allocator)
	for inst, i in ck_insts {
		if inst.used && inst.tmpl >= 0 && inst.tmpl < len(ck_tmpls) {
			append(&insts_by_tmpl[inst.tmpl], i)
		}
	}
	for ti in 0 ..< len(ck_tmpls) {
		bucket := insts_by_tmpl[ti]
		if len(bucket) == 0 {
			continue
		}
		t := ck_tmpls[ti]
		base: string
		if t.lambda_node != 0 {
			owner, local := ld_module_of_pos(nodes[t.lambda_node].pos)
			if owner != 0 {
				// a lambda of an imported module: named by the module and its position in its file, so the name does not
				// depend on how many lambdas the rest of the program has
				base = fmt.aprintf("%slambda_%d", ld_prefix_text(owner), local)
			} else {
				base = fmt.aprintf("lambda_%d", t.def_index)
			}
		} else if t.slot {
			base = fmt.aprintf("%s__def%d", intern_get(t.name), t.def_index)
		} else {
			base = intern_get(t.name)
		}
		number := 0
		for i in bucket {
			name: string
			if number == 0 {
				name = fmt.aprintf("py_%s", base)
			} else {
				name = fmt.aprintf("py_%s__%d", base, number)
			}
			for taken[name] {
				name = fmt.aprintf("%s_", name)
			}
			taken[name] = true
			ck_insts[i].cname = name
			number += 1
		}
	}
}

// Policy switches for rules where docs/DESIGN.md and tests/ pull in different directions.
// Joining int/float/Num operands of an if-expression, value-context and/or and min/max into Num.
CK_MIX_NUMERIC_JOIN :: true
// Extra proofs that an int exponent is non-negative (exact: the result stays an int): len()/abs() calls, sums,
// products and floor quotients of proofs, `x % <positive literal>`. On, following "match CPython when feasible".
CK_POW_EXTENDED_NONNEG :: true
// A `for` range variable that is provably >= 0 and not reassigned in the body counts as a proof.
CK_POW_RANGE_VAR_NONNEG :: true
// Accept every `**` that involves a float or Num operand (a negative base with a fractional exponent is
// complex in Python and cannot be matched, so the default rejects what DESIGN.md rejects).
CK_POW_FLOAT_ANY :: false

// Rounds before the last one are lenient: a numeric value stored into an INFERRED variable is accepted whatever its
// tags, because the types computed so far may be stale (a declared slot that a later statement widens still looks
// narrower). The last round, in which nothing widened, is strict and its annotations are the result.
ck_strict: bool

// Set right before ck_expr by a position that CONSUMES a dict view (see TY_VIEW); ck_expr clears it on entry, so only the
// expression itself, never its sub-expressions, is exempt. Everywhere else a view-typed expression is a compile error.
ck_view_ok: bool

// ck_expr for an operand in a position that consumes a dict view when `ok` is true.
ck_expr_view :: proc(n: u32, ok: bool) -> Type_Id {
	ck_view_ok = ok
	return ck_expr(n, false)
}

ck_progress_round: int

ck_round_label :: proc(round: int) -> string {
	if ck_strict {
		return "final pass"
	}
	return fmt.tprintf("round %d", round + 1)
}

check :: proc() {
	native_desugar_imports()
	ck_init()
	ck_prescan_walrus_funcs()
	warnings_prepare()
	ck_strict = false
	ck_top_order = make(map[u32]int)
	for stmt, i in list_get(nodes[module_root].a) {
		p := nodes[stmt].pos
		if _, seen := ck_top_order[p]; !seen {
			ck_top_order[p] = i
		}
	}
	for round := 0; round < 100000; round += 1 {
		ck_progress_round = round
		ck_changed = false
		clear(&ck_identity_pending)
		ck_reset()
		ck_collect_imports()
		ck_collect_class_syms()
		ck_collect_funcs()
		ck_collect_classes()
		free_all(context.temp_allocator)
		if progress_mode != .Off {
			progress_stage_update("%s: module statements", ck_round_label(round))
		}
		ck_check_module()
		free_all(context.temp_allocator)
		ck_collect_lib_global_targets()
		if len(ck_dir_mods) > 0 {
			for &sym in symbols {
				if sym.kind != .Global {
					continue
				}
				sname := intern_get(sym.name)
				owner := 0
				if strings.has_prefix(sname, "__canopy_m") {
					rest := sname[len("__canopy_m"):]
					j := 0
					for j < len(rest) && rest[j] >= '0' && rest[j] <= '9' {
						owner = owner * 10 + int(rest[j] - '0')
						j += 1
					}
					if j == 0 || j >= len(rest) || rest[j] != '_' {
						owner = -1
					}
				} else if strings.has_prefix(sname, "__canopy_") || strings.has_prefix(sname, "__genexpr_") || strings.has_prefix(sname, "__comp_") {
					owner = -1
				}
				if owner >= 0 && ck_dir_mods[owner] {
					sym.needs_set_flag = true
				}
			}
		}
		for i := 0; i < len(ck_funcs); i += 1 {
			if progress_stage_due() {
				progress_stage_update("%s: %d/%d functions", ck_round_label(round), i + 1, len(ck_funcs))
			}
			ck_check_func(i)
			free_all(context.temp_allocator)
		}
		if !ck_changed && (ck_strict || (!ck_eval_globals && len(ck_eval_func_indices) > 0)) {
			ck_check_calls()
		}
		ck_class_finish()
		free_all(context.temp_allocator)
		if ck_changed {
			ck_strict = false
			continue
		}
		if ck_strict {
			ck_resolve_defaults()
			ck_identity_resolve()
			ck_elide_unbound_globals()
			ck_finalize()
			return
		}
		resolved := ck_resolve_rets()
		if ck_class_resolve_rets() || resolved {
			continue
		}
		ck_strict = true
	}
	fatal(0, "internal error: the Num slot analysis did not converge")
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

Ck_Func :: struct {
	node:      u32, // Func_Def node
	sym:       u32, // its symbol
	reads:     [dynamic]u32, // global variable symbols read by the body
	read_nodes: [dynamic]u32, // global variable Name nodes read by the body
	calls:     [dynamic]u32, // function symbols called by the body
	named:     [dynamic]u32, // methods that a call by name in the body (ck_note_dynamic) may run: only those of a class that exists when the call runs
	pallowed:    [dynamic]u32, // parameter i: the tag mask its declared type may grow to (0: it never holds a Num)
	ret_allowed: u32, // the same for the return type
	inst:        int, // index in ck_insts of the instance this entry checks
	inferred:    bool, // the return type is inferred from the returns of the body
	spec:        bool, // a specialised copy (instance of a generic function) or a lambda: P2 applies
	dyn_calls:   bool, // the body makes a dynamic call (a call through a value)
	method:      u32, // cmethods index when this entry is a method of a class (then `inst` is -1), else 0
	top_order:   int, // precomputed ck_order_pos(ck_fn_pos(fn))
}

// A declared int/float/bool variable or parameter: its slot key (see ck_key) and the tags it may take on.
Ck_Slot :: struct {
	key:     u64,
	allowed: u32,
}

// A call of a user function made by module-level code (it runs the callee at that point).
Ck_Site :: struct {
	pos:      u32,
	callee:   u32, // function symbol
	assigned: []u64, // bit set of the symbols definitely assigned at the call
	may:      []u64, // bit set of the symbols possibly currently bound at the call
	dyn:      bool, // a dynamic call (callee == 0): it may reach any function that escapes
	top_pos:  u32, // position of the module-level statement that makes the call
	top_order: int, // precomputed ck_order_pos(top_pos)
}

// Definite-assignment state: bit sets indexed by symbol id; `dead` = unreachable (everything holds).
// `must`: definitely assigned. `may`: possibly assigned.
Ck_Flow :: struct {
	must: [dynamic]u64,
	may:  [dynamic]u64,
	live: [dynamic]u64, // possibly currently bound (assigned on some reaching path and not definitely deleted)
	dead: bool,
}

Ck_Loop :: struct {
	exit: Ck_Flow, // join of the states at the `break`s of this loop (dead when there is none)
	cont: Ck_Flow, // join of the states at the `continue`s
}

Ck_Builtin_Entry :: struct {
	name:    Name_Id,
	builtin: Builtin,
}

CK_BUILTINS := [?]Ck_Builtin_Entry {
	{.Print, .Print}, {.Len, .Len}, {.Abs, .Abs}, {.Min, .Min}, {.Max, .Max},
	{.Int, .Int}, {.Float, .Float}, {.Str, .Str}, {.Bool, .Bool}, {.Range, .Range},
}

// Python builtins we know but do not support: a better message than "undefined".
CK_PY_BUILTINS := [?]string {
	"all", "any", "ascii", "bin", "breakpoint", "bytearray", "bytes", "callable", "chr",
	"classmethod", "complex", "delattr", "dict", "dir", "divmod", "enumerate", "filter",
	"format", "frozenset", "getattr", "globals", "hasattr", "hash", "help", "hex", "id",
	"input", "isinstance", "issubclass", "iter", "list", "locals", "map", "memoryview",
	"next", "object", "oct", "open", "ord", "pow", "property", "repr", "reversed", "round",
	"set", "setattr", "slice", "sorted", "staticmethod", "sum", "super", "tuple", "type",
	"vars", "zip", "exit", "quit",
}

// Module & function scopes stored as dense stamp-indexed arrays keyed by interned Name_Id (O(1), zero hashing).
ck_glob_sym:     [dynamic]u32
ck_glob_gen:     [dynamic]int
ck_glob_cur_gen: int
ck_glob_names:   [dynamic]u32 // distinct global names bound this round

ck_local_sym:     [dynamic]u32
ck_local_gen:     [dynamic]int
ck_local_cur_gen: int
ck_local_syms:    [dynamic]u32 // symbols bound in the current function (for dir())

ck_glob_get :: #force_inline proc(name: u32) -> (u32, bool) {
	idx := int(name)
	if idx < len(ck_glob_gen) && ck_glob_gen[idx] == ck_glob_cur_gen {
		return ck_glob_sym[idx], true
	}
	return 0, false
}

ck_glob_set :: #force_inline proc(name: u32, sym: u32) {
	idx := int(name)
	if idx >= len(ck_glob_gen) {
		new_len := max(idx + 64, len(intern_names) + 64)
		resize(&ck_glob_gen, new_len)
		resize(&ck_glob_sym, new_len)
	}
	if ck_glob_gen[idx] != ck_glob_cur_gen {
		ck_glob_gen[idx] = ck_glob_cur_gen
		append(&ck_glob_names, name)
	}
	ck_glob_sym[idx] = sym
}

ck_local_get :: #force_inline proc(name: u32) -> (u32, bool) {
	idx := int(name)
	if idx < len(ck_local_gen) && ck_local_gen[idx] == ck_local_cur_gen {
		return ck_local_sym[idx], true
	}
	return 0, false
}

ck_local_set :: #force_inline proc(name: u32, sym: u32) {
	idx := int(name)
	if idx >= len(ck_local_gen) {
		new_len := max(idx + 64, len(intern_names) + 64)
		resize(&ck_local_gen, new_len)
		resize(&ck_local_sym, new_len)
	}
	if ck_local_gen[idx] != ck_local_cur_gen {
		ck_local_gen[idx] = ck_local_cur_gen
		append(&ck_local_syms, sym)
	}
	ck_local_sym[idx] = sym
}

ck_top_order:   map[u32]int // position of each top-level statement of the flattened module -> execution order index
ck_funcs:       [dynamic]Ck_Func
ck_func_of:     map[u32]int // function symbol -> index in ck_funcs
ck_sites:       [dynamic]Ck_Site
ck_mod_end_must: [dynamic]u64 // globals definitely assigned at the end of ck_check_module
ck_slot_masks:  map[u64]u32 // slot key -> tag mask the slot has had to grow to; survives the rounds
ck_slot_of:     map[u32]Ck_Slot // declared int/float/bool variable/parameter symbol -> its slot (this round)
ck_value_vars:  map[u64]bool // key (func node, name) -> annotated variable widened to Value (persists)
ck_value_params: map[u64]bool // key (func/method/instance node, parameter name) -> annotated parameter is Value (persists)
ck_value_rets:  map[u64]bool // key (func/method/instance node, 0) -> declared return widened to Value (persists)
ck_builtin_ids: [dynamic][2]u32 // (name, symbol) of the builtins, created once
ck_sym_mark:    int // len(symbols) after the builtins
ck_types_mark:  int // len(types) before the first function type
ck_changed:     bool // a slot became Num in this round
ck_cur_func:    u32 // Func_Def node being checked, 0 at module level
ck_cur_fi:      int // index in ck_funcs of the function being checked
ck_flow_base:   u32 // symbol base offset for per-function ck_flow bitsets (0 at module level)
ck_cur_ret:     Type_Id
ck_depth:       int // block nesting depth (0 = statements directly in the module)
ck_flow:        Ck_Flow
ck_loops:       [dynamic]Ck_Loop
ck_nonneg:      [dynamic]u32 // symbols of range loop variables provably >= 0 in the current body
ck_var_types:   map[u64]Type_Id // the join of everything stored into each unannotated variable (key: ck_key); survives the rounds
ck_declared:    map[u32]bool // symbols with a declared type (annotated variables, parameters), this round
ck_bound:       map[u32]bool // symbols bound by a statement seen earlier (in text order) in this round
ck_typing:      map[u32]u32 // typing name (Union, Optional) -> byte position of the import that brings it in
ck_comp_vars:   [dynamic][2]u32 // (name, symbol) of the comprehension variables in scope, innermost last
ck_new_builtins: map[u32]Builtin // list tuple dict repr type isinstance sum ord chr
ck_method_opened:     [dynamic]bool // per-round: method mi already had ck_open_method called
ck_all_methods_opened: bool // per-round: dynamic getattr already opened every method
ck_all_cls_by_name:   bool // per-round: dynamic setattr/delattr already marked every class by_name
ck_all_cls_all_flags: bool // per-round: dynamic delattr already marked every class all_flags
ck_named_stamp:       [dynamic]int // per-func O(1) dedup stamp for ck_funcs[ck_cur_fi].named
ck_named_gen:         int
CK_NF_RESERVED  :: u8(1 << 0)
CK_NF_MOD_ALIAS :: u8(1 << 1)
CK_NF_FROM_IMP  :: u8(1 << 2)
CK_NF_SYS       :: u8(1 << 3)
ck_reserved_flags:   [dynamic]u8 // dense per-intern-id flag (non-zero => ck_is_reserved)
ck_name_flags:       [dynamic]u8 // dense per-intern-id bitmask of CK_NF_* for fast reserved/import checks
ck_name_flags_ready: bool
ck_nm:          Ck_Names

Ck_Names :: struct {
	list, tuple, dict, typing, union_, optional, sys, argv, set_, frozenset_: u32,
}

CK_NEW_BUILTINS := [?]struct {
	text:    string,
	builtin: Builtin,
} {
	{"list", .List}, {"tuple", .Tuple}, {"dict", .Dict}, {"repr", .Repr}, {"type", .Type}, {"__canopy_type", .Type},
	{"isinstance", .Isinstance}, {"sum", .Sum}, {"ord", .Ord}, {"chr", .Chr},
	{"__canopy_unpack", .Unpack},
	{"__canopy_exc", .Cur_Exc},
	{"NotImplemented", .Not_Implemented},
	{"issubclass", .Issubclass},
	{"set", .Set}, {"frozenset", .Frozenset},
	{"enumerate", .Enumerate}, {"zip", .Zip}, {"sorted", .Sorted}, {"reversed", .Reversed},
	{"hasattr", .Hasattr}, {"getattr", .Getattr}, {"setattr", .Setattr}, {"delattr", .Delattr}, {"globals", .Globals},
	{"format", .Format}, {"<format>", .Format},
	{"Ellipsis", .Ellipsis},
	{"__debug__", .Dunder_Debug},
	{"any", .Any}, {"all", .All},
	{"__canopy_closure", .Closure}, {"__canopy_cell", .Cell}, {"__canopy_cell_get", .Cell_Get}, {"__canopy_cell_del", .Cell_Del}, {"__canopy_cell_set", .Cell_Set},
	{"__canopy_bytes", .Bytes_Lit}, {"bytes", .Bytes}, {"bytearray", .Bytearray}, {"memoryview", .Memoryview},
	{"property", .Property}, {"classmethod", .Classmethod}, {"staticmethod", .Staticmethod},
	{"callable", .Misc_Fn}, {"hash", .Misc_Fn}, {"id", .Misc_Fn}, {"divmod", .Misc_Fn}, {"pow", .Misc_Fn}, {"round", .Misc_Fn},
	{"bin", .Misc_Fn}, {"oct", .Misc_Fn}, {"hex", .Misc_Fn}, {"ascii", .Misc_Fn},
	{"dir", .Misc_Fn},
	{"__canopy_yield", .Yield}, {"__canopy_yield_from", .Yield_From},
	{"next", .Next}, {"iter", .Iter},
	{"__canopy_iter", .Iter},
	{"__canopy_with_enter", .With_Fn}, {"__canopy_with_exit", .With_Fn}, {"__canopy_with_exit_none", .With_Fn},
	{"__canopy_with_aenter", .With_Fn}, {"__canopy_with_aexit", .With_Fn}, {"__canopy_with_aexit_none", .With_Fn},
	{"__canopy_pybridge_import", .Pybridge_Fn}, {"__canopy_pybridge_from", .Pybridge_Fn},
	{"__canopy_aiter", .With_Fn}, {"__canopy_anext", .With_Fn}, {"__canopy_await", .Await},
	{"__canopy_match_args", .With_Fn},
	{"__canopy_interp", .With_Fn}, {"__canopy_template", .With_Fn},
	{"frozendict", .Frozendict},
	{"complex", .Complex_Cls},
	{"super", .Super_Cls},
	{"slice", .Slice_Cls},
	{"sentinel", .Sentinel_Cls},
	{"vars", .Vars},
	{"map", .Map},
	{"filter", .Filter},
	{"open", .Open},
	{"__canopy_prepare", .Cls_Prepare},
	{"__canopy_ns_req", .Cls_Ns_Req},
	{"__canopy_ns_set", .Cls_Ns_Set},
	{"__canopy_mkmod", .Mod_New},
	{"__canopy_set_names", .Cls_Set_Names},
	{"__canopy_mod_set", .Mod_Set},
	{"__canopy_mod_star", .Mod_Star},
	{"__canopy_star_get", .Mod_Star_Get},
	{"__canopy_import", .Dunder_Import},
	{"aiter", .Aiter},
	{"anext", .Anext},
}

// How a subscript is used.
Ck_Sub_Mode :: enum {
	Load,
	Store,
	Aug,
	Del,
}

// The built-in exception classes (the runtime's RT_EXC_LIST and BaseException): names that read as class Values.
CK_EXC_NAMES :: [?]string {
	"BaseException", "Exception", "GeneratorExit", "SystemExit", "KeyboardInterrupt", "StopIteration",
	"StopAsyncIteration", "ArithmeticError", "AssertionError", "AttributeError", "BufferError", "EOFError",
	"ImportError", "LookupError", "MemoryError", "NameError", "OSError", "ReferenceError", "RuntimeError",
	"SyntaxError", "SystemError", "TypeError", "ValueError", "Warning", "FloatingPointError", "OverflowError",
	"ZeroDivisionError", "ModuleNotFoundError", "IndexError", "KeyError", "UnboundLocalError", "BlockingIOError",
	"ChildProcessError", "ConnectionError", "FileExistsError", "FileNotFoundError", "InterruptedError",
	"IsADirectoryError", "NotADirectoryError", "PermissionError", "ProcessLookupError", "TimeoutError",
	"BrokenPipeError", "ConnectionAbortedError", "ConnectionRefusedError", "ConnectionResetError",
	"NotImplementedError", "PythonFinalizationError", "RecursionError", "IndentationError", "TabError",
	"UnicodeError", "UnicodeDecodeError", "UnicodeEncodeError", "UnicodeTranslateError", "BytesWarning",
	"DeprecationWarning", "EncodingWarning", "FutureWarning", "ImportWarning", "PendingDeprecationWarning",
	"ResourceWarning", "RuntimeWarning", "SyntaxWarning", "UnicodeWarning", "UserWarning",
	"BaseExceptionGroup", "ExceptionGroup", "IOError", "EnvironmentError",
}

ck_init :: proc() {
	n_names := len(intern_names) + 64
	resize(&ck_glob_sym, n_names)
	resize(&ck_glob_gen, n_names)
	resize(&ck_local_sym, n_names)
	resize(&ck_local_gen, n_names)
	ck_base_bindings_ready = false
	clear(&ck_lib_gt_nodes)
	ck_lib_gt_scanned = 1
	ck_loops = make([dynamic]Ck_Loop, 0, 8)
	ck_nonneg = make([dynamic]u32, 0, 8)
	ck_func_of = make(map[u32]int)
	ck_slot_masks = make(map[u64]u32)
	ck_slot_of = make(map[u32]Ck_Slot)
	ck_value_vars = make(map[u64]bool)
	ck_value_params = make(map[u64]bool)
	ck_value_rets = make(map[u64]bool)
	ck_var_types = make(map[u64]Type_Id)
	ck_declared = make(map[u32]bool)
	ck_bound = make(map[u32]bool)
	ck_typing = make(map[u32]u32)
	ck_new_builtins = make(map[u32]Builtin)
	ck_imports_init()
	ck_tmpl_of_node = make(map[u32]int)
	ck_lambda_tmpl = make(map[u32]int)
	ck_tmpl_lambda_count = 0
	ck_tmpl_name_counts = make(map[u32]int)
	ck_inst_index = make(map[string]int)
	ck_if_orig = make(map[u32][2]u32)
	ck_sym_tmpl = make(map[u32]int)
	ck_inst_of_sym_map = make(map[u32]int)
	ck_slot_names = make(map[u32]bool)
	ck_rt_errors = make(map[u32]Ck_Rt_Error)
	ck_slot_forced = make(map[u32]bool)
	ck_dir_funcs = make(map[u32]bool)
	ck_dir_mods = make(map[int]bool)
	for entry in CK_BUILTINS {
		sym := sym_add(Symbol{name = u32(entry.name), kind = .Builtin, builtin = entry.builtin})
		append(&ck_builtin_ids, [2]u32{u32(entry.name), sym})
	}
	dunder := u32(Name_Id.Dunder_Name)
	append(&ck_builtin_ids, [2]u32{dunder, sym_add(Symbol{name = dunder, kind = .Builtin, type = TY_STR})})
	for entry in CK_NEW_BUILTINS {
		// any and all take two symbol ids (and two interned names): register them only when the program mentions the names, so that every
		// other program keeps the symbol numbers, and the C names built from them, that it had before they existed
		if (entry.builtin == .Any || entry.builtin == .All || entry.builtin == .Bytes_Lit || entry.builtin == .Bytes || entry.builtin == .Bytearray || entry.builtin == .Memoryview || entry.builtin == .Misc_Fn || entry.builtin == .Yield || entry.builtin == .Yield_From || entry.builtin == .Next || entry.builtin == .Iter || entry.builtin == .With_Fn || entry.builtin == .Pybridge_Fn || entry.builtin == .Mod_Star || entry.builtin == .Mod_Star_Get || entry.builtin == .Await || entry.builtin == .Map || entry.builtin == .Filter || entry.builtin == .Open) && entry.text not_in intern_map {
			continue
		}
		if entry.builtin == .Dunder_Debug && entry.text not_in intern_map {
			continue
		}
		id := intern(entry.text)
		sym := sym_add(Symbol{name = id, kind = .Builtin, builtin = entry.builtin})
		append(&ck_builtin_ids, [2]u32{id, sym})
		ck_new_builtins[id] = entry.builtin
	}
	for text in CK_EXC_NAMES {
		id := intern(text)
		sym := sym_add(Symbol{name = id, kind = .Builtin, builtin = .Exc_Class})
		append(&ck_builtin_ids, [2]u32{id, sym})
	}
	ck_nm = Ck_Names {
		list     = intern("list"),
		tuple    = intern("tuple"),
		dict     = intern("dict"),
		set_     = intern("set"),
		frozenset_ = intern("frozenset"),
		typing   = intern("typing"),
		union_   = intern("Union"),
		optional = intern("Optional"),
		sys      = intern("sys"),
		argv     = intern("argv"),
	}
	ck_sym_mark = len(symbols)
	// The Num types other than {int, float} exist before the mark so that their ids are stable over the rounds
	// (ck_var_types stores Type_Ids).
	type_num(NUM_INT | NUM_BOOL)
	type_num(NUM_FLOAT | NUM_BOOL)
	type_num(NUM_INT | NUM_FLOAT | NUM_BOOL)
	ck_class_prepare()
	ck_prescan_attrs(nodes[module_root].a)
	native_bindings_build()
	ck_build_reserved_flags()
	ck_types_mark = len(types)
}

ck_reset :: proc() {
	ck_object_sym = 0
	ck_eval_sym = 0
	ck_exec_sym = 0
	ck_compile_sym = 0
	ck_import_sym = 0
	ck_input_sym = 0
	resize(&symbols, ck_sym_mark)
	resize(&types, ck_types_mark)
	ck_glob_cur_gen += 1
	clear(&ck_glob_names)
	ck_imports_reset()
	for entry in ck_builtin_ids {
		ck_glob_set(entry[0], entry[1])
	}
	clear(&ck_func_of)
	clear(&ck_funcs)
	clear(&ck_sites)
	clear(&ck_mod_end_must)
	clear(&ck_slot_of)
	clear(&ck_declared)
	clear(&ck_bound)
	clear(&ck_typing)
	clear(&ck_comp_vars)
	clear(&ck_sym_tmpl)
	clear(&ck_inst_of_sym_map)
	clear(&ck_slot_names)
	clear(&ck_eval_func_indices)
	clear(&ck_method_opened)
	ck_all_methods_opened = false
	ck_all_cls_by_name = false
	ck_all_cls_all_flags = false
	for i in 0 ..< len(ck_tmpls) {
		t := &ck_tmpls[i]
		t.sym = 0
		t.slot = false
		t.slot_sym = 0
		t.escapes = false
		t.dyn_inst = -1
		t.esc = nil
		clear(&ck_esc_log)
	}
	for i in 0 ..< len(ck_insts) {
		inst := &ck_insts[i]
		inst.sym = 0
		inst.used = false
		inst.dyn = false
	}
}

ck_key :: proc(func: u32, name: u32) -> u64 {
	return u64(func) << 32 | u64(name)
}

ck_build_reserved_flags :: proc() {
	max_id := u32(Name_Id.Range)
	if u32(Name_Id.Dunder_Name) > max_id {
		max_id = u32(Name_Id.Dunder_Name)
	}
	for id in ck_new_builtins {
		if id > max_id {
			max_id = id
		}
	}
	resize(&ck_reserved_flags, int(max_id) + 1)
	for i := u32(Name_Id.Print); i <= u32(Name_Id.Range); i += 1 {
		ck_reserved_flags[i] = CK_NF_RESERVED
	}
	ck_reserved_flags[u32(Name_Id.Dunder_Name)] = CK_NF_RESERVED
	for id in ck_new_builtins {
		ck_reserved_flags[id] = CK_NF_RESERVED
	}
}

ck_build_name_flags :: proc() {
	max_id := len(ck_reserved_flags) - 1
	if ck_sys_imported && int(ck_nm.sys) > max_id {
		max_id = int(ck_nm.sys)
	}
	for id in ck_mod_aliases {
		if int(id) > max_id {
			max_id = int(id)
		}
	}
	for id in ck_from_pos {
		if int(id) > max_id {
			max_id = int(id)
		}
	}
	clear(&ck_name_flags)
	resize(&ck_name_flags, max_id + 1)
	copy(ck_name_flags[:len(ck_reserved_flags)], ck_reserved_flags[:])
	if ck_sys_imported {
		ck_name_flags[ck_nm.sys] |= CK_NF_SYS
	}
	for id in ck_mod_aliases {
		ck_name_flags[id] |= CK_NF_MOD_ALIAS
	}
	for id in ck_from_pos {
		ck_name_flags[id] |= CK_NF_FROM_IMP
	}
	ck_name_flags_ready = true
}

// Names a program may never bind: builtins we support, the banned dynamic-code names, `__name__`.
ck_is_reserved :: proc(name: u32) -> bool {
	if len(ck_reserved_flags) > 0 {
		return int(name) < len(ck_reserved_flags) && ck_reserved_flags[name] != 0
	}
	return (name >= u32(Name_Id.Print) && name <= u32(Name_Id.Range)) || name == u32(Name_Id.Dunder_Name) || name in ck_new_builtins
}

ck_check_reserved :: proc(name: u32, pos: u32, what: string) {
	if ck_name_flags_ready && (int(name) >= len(ck_name_flags) || ck_name_flags[name] == 0) {
		return
	}
	if ck_sys_imported && name == ck_nm.sys {
		if ld_pos_is_lib_or_tp(pos) && (what == "declare parameter" || (ck_cur_func != 0 && (what == "assign to" || what == "use as a comprehension variable"))) {
			return
		}
		fatal(pos, "cannot %s 'sys': it names the imported module sys, which cannot be rebound (only len(sys.argv), sys.argv[k] and sys.argv[k:...] with a literal k >= 1 are supported)", what)
	}
	if _, imported := ck_mod_aliases[name]; imported {
		if ld_pos_is_lib_or_tp(pos) && (what == "declare parameter" || (ck_cur_func != 0 && (what == "assign to" || what == "use as a comprehension variable"))) {
			return
		}
		fatal(pos, "cannot %s '%s': it names an imported module", what, intern_get(name))
	}
	if _, imported := ck_from_pos[name]; imported {
		fatal(pos, "cannot %s '%s': it is an imported name", what, intern_get(name))
	}
	if ck_is_reserved(name) {
		// a local variable of a function of a CPython Lib module may be named like a builtin (os.py: `for dir in ...`) as long as the function never calls that name
		if ck_cur_func != 0 && (what == "assign to" || what == "use as a comprehension variable") && ck_lib_shadow_ok(ck_cur_func, name) {
			return
		}
		fatal(pos, "cannot %s '%s': it is a builtin name and builtins cannot be shadowed", what, intern_get(name))
	}
}

// ---------------------------------------------------------------------------
// Definite-assignment flow states
// ---------------------------------------------------------------------------

ck_flow_new :: proc(dead: bool) -> Ck_Flow {
	return Ck_Flow {
		must = make([dynamic]u64, 0, 4, context.temp_allocator),
		may = make([dynamic]u64, 0, 4, context.temp_allocator),
		live = make([dynamic]u64, 0, 4, context.temp_allocator),
		dead = dead,
	}
}

ck_bits_clone :: proc(bits: [dynamic]u64) -> [dynamic]u64 {
	c := make([dynamic]u64, len(bits), len(bits) + 4, context.temp_allocator)
	copy(c[:], bits[:])
	return c
}

ck_flow_clone :: proc(f: Ck_Flow) -> Ck_Flow {
	return Ck_Flow{must = ck_bits_clone(f.must), may = ck_bits_clone(f.may), live = ck_bits_clone(f.live), dead = f.dead}
}

ck_bits_set :: proc(bits: ^[dynamic]u64, sym: u32) {
	if sym < ck_flow_base {
		return
	}
	idx := sym - ck_flow_base
	word := int(idx / 64)
	for len(bits) <= word {
		append(bits, 0)
	}
	bits[word] |= u64(1) << (idx % 64)
}

ck_bits_has :: proc(bits: []u64, sym: u32) -> bool {
	if sym < ck_flow_base {
		return false
	}
	idx := sym - ck_flow_base
	word := int(idx / 64)
	return word < len(bits) && bits[word] & (u64(1) << (idx % 64)) != 0
}

ck_mod_bits_has :: proc(bits: []u64, sym: u32) -> bool {
	word := int(sym / 64)
	return word < len(bits) && bits[word] & (u64(1) << (sym % 64)) != 0
}

ck_flow_set :: proc(f: ^Ck_Flow, sym: u32) {
	ck_bits_set(&f.must, sym)
	ck_bits_set(&f.may, sym)
	ck_bits_set(&f.live, sym)
}

// State after two paths meet: definitely assigned on both, possibly assigned on either.
// A dead path contributes nothing.
ck_flow_merge :: proc(a, b: Ck_Flow) -> Ck_Flow {
	if a.dead {
		return ck_flow_clone(b)
	}
	if b.dead {
		return ck_flow_clone(a)
	}
	r := ck_flow_new(false)
	for i in 0 ..< min(len(a.must), len(b.must)) {
		append(&r.must, a.must[i] & b.must[i])
	}
	for i in 0 ..< max(len(a.may), len(b.may)) {
		word_a := a.may[i] if i < len(a.may) else 0
		word_b := b.may[i] if i < len(b.may) else 0
		append(&r.may, word_a | word_b)
	}
	for i in 0 ..< max(len(a.live), len(b.live)) {
		word_a := a.live[i] if i < len(a.live) else 0
		word_b := b.live[i] if i < len(b.live) else 0
		append(&r.live, word_a | word_b)
	}
	return r
}

// Names assigned somewhere in a loop body may be assigned when control reaches the head of the loop
// again: mark them possibly assigned.
ck_may_name :: proc(target: u32) {
	if nodes[target].kind != .Name {
		return
	}
	name := nodes[target].a
	sym: u32
	if ck_cur_func != 0 {
		found: bool
		sym, found = ck_local_get(name)
		if !found {
			return
		}
	} else {
		existing, found := ck_glob_get(name)
		if !found || symbols[existing].kind != .Global {
			return
		}
		sym = existing
	}
	ck_bits_set(&ck_flow.may, sym)
	ck_bits_set(&ck_flow.live, sym)
}

ck_record_site :: proc(pos: u32, callee: u32, dyn: bool) {
	bits := make([]u64, len(ck_flow.must), context.allocator)
	copy(bits, ck_flow.must[:])
	may_bits := make([]u64, len(ck_flow.live), context.allocator)
	copy(may_bits, ck_flow.live[:])
	append(&ck_sites, Ck_Site{pos = pos, callee = callee, assigned = bits, may = may_bits, dyn = dyn, top_pos = ck_top_pos, top_order = ck_order_pos(ck_top_pos)})
}

ck_loop_prescan :: proc(ref: u32) {
	for stmt in list_get(ref) {
		nd := nodes[stmt]
		ck_prescan_walrus(stmt)
		#partial switch nd.kind {
		case .Assign:
			ck_may_name(nd.a)
			for extra_target in list_get(nd.c) {
				ck_may_name(extra_target)
			}
		case .Ann_Assign, .Aug_Assign:
			ck_may_name(nd.a)
		case .Del:
			for t in list_get(nd.a) {
				ck_kill_name(t)
			}
		case .If:
			ck_loop_prescan(nd.b)
			ck_loop_prescan(nd.c)
		case .While:
			ck_loop_prescan(nd.b)
		case .For:
			ck_may_name(nd.a)
			ck_loop_prescan(nd.c)
		case .Try:
			for blk in ck_try_blocks(nd) {
				ck_loop_prescan(blk)
			}
		}
	}
}

// Is `target` a Name node with this interned name?
ck_is_name :: proc(target: u32, name: u32) -> bool {
	return nodes[target].kind == .Name && nodes[target].a == name
}

// Does the statement list assign the name anywhere?
ck_assigns_name :: proc(ref: u32, name: u32) -> bool {
	for stmt in list_get(ref) {
		nd := nodes[stmt]
		#partial switch nd.kind {
		case .Assign:
			if ck_is_name(nd.a, name) {
				return true
			}
			for extra_target in list_get(nd.c) {
				if ck_is_name(extra_target, name) {
					return true
				}
			}
		case .Ann_Assign, .Aug_Assign:
			if ck_is_name(nd.a, name) {
				return true
			}
		case .If:
			if ck_assigns_name(nd.b, name) || ck_assigns_name(nd.c, name) {
				return true
			}
		case .While:
			if ck_assigns_name(nd.b, name) {
				return true
			}
		case .For:
			if ck_is_name(nd.a, name) || ck_assigns_name(nd.c, name) {
				return true
			}
		case .Try:
			for blk in ck_try_blocks(nd) {
				if ck_assigns_name(blk, name) {
					return true
				}
			}
		}
	}
	return false
}

// ---------------------------------------------------------------------------
// Slots: how a value may be stored into a typed place
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Gradual typing helpers (docs/DESIGN.md M2.1)
// ---------------------------------------------------------------------------

// The join of the types of two things stored in one variable (or the two branches of a conditional expression).
// TY_INVALID means "not known yet" (rounds before the last) and joins with anything.
ck_vjoin :: proc(a, b: Type_Id) -> Type_Id {
	if a == b || b == TY_INVALID {
		return a
	}
	if a == TY_INVALID {
		return b
	}
	am := ck_mask(a)
	bm := ck_mask(b)
	if am != 0 && bm != 0 {
		return type_num(am | bm)
	}
	return TY_VALUE
}

// A type error found while checking. In the rounds before the last one the types of variables may still be too narrow
// (a later assignment widens them), so the round goes on with the unknown type; the strict last round reports it.
// In a specialised copy (P2) the strict round makes it a run-time error instead: the operation gets type Value and the
// Rt_Error flag (see ck_attach_pending).
ck_terr :: proc(pos: u32, format: string, args: ..any) -> Type_Id {
	if ck_strict {
		if ck_spec {
			if !ck_has_pending {
				ck_pending = Ck_Rt_Error{kind = "TypeError", message = fmt.aprintf(format, ..args)}
				ck_has_pending = true
			}
			return TY_VALUE
		}
		fatal(pos, format, ..args)
	}
	return TY_INVALID
}

// Attach the pending ill-typed operation of a specialised copy to node `n` (an expression or a statement).
// A feature the compiler does not support (CPython runs the code): an error even in a specialised copy.
ck_unsupported :: proc(pos: u32, format: string, args: ..any) -> Type_Id {
	if ck_strict {
		fatal(pos, format, ..args)
	}
	return TY_INVALID
}

// Attach the pending ill-typed operation of a specialised copy to node `n` (an expression or a statement).
ck_attach_pending :: proc(n: u32) -> bool {
	if !ck_has_pending {
		return false
	}
	ck_has_pending = false
	nodes[n].flags += {.Rt_Error}
	ck_rt_errors[n] = ck_pending
	return true
}

// Is the condition of an `if` decided by `isinstance` (or `not isinstance`) for the static types? The answer in `value`.
ck_const_cond :: proc(n: u32) -> (known: bool, value: bool) {
	nd := nodes[n]
	if nd.kind == .Unary && nd.op == .Not {
		inner_known, inner_value := ck_const_cond(nd.a)
		return inner_known, !inner_value
	}
	if nd.kind == .Call && nd.builtin == .Isinstance && nd.e != 0 {
		return true, nd.e == 1
	}
	return false, false
}

// The return slot of an inferred function takes the type of a returned value.
ck_ret_note :: proc(vt: Type_Id) {
	fn := ck_funcs[ck_cur_fi]
	if fn.method != 0 {
		ck_method_ret_note(fn, vt)
		return
	}
	inst := &ck_insts[fn.inst]
	joined := ck_vjoin(inst.ret, vt)
	if joined != inst.ret {
		inst.ret = joined
		types[symbols[fn.sym].type].a = joined
		ck_cur_ret = joined
		ck_changed = true
	}
}

// A lambda may only use its own parameters, module-level names and builtins: a variable of the enclosing function or of an
// enclosing comprehension would be a closure.
ck_closure_walk :: proc(n: u32, bound: ^map[u32]bool) {
	if n == 0 {
		return
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Name:
		if !bound^[nd.a] {
			captured := false
			if ck_cur_func != 0 {
				_, captured = ck_local_get(nd.a)
			}
			for v in ck_comp_vars {
				if v[0] == nd.a {
					captured = true
				}
			}
			if captured {
				fatal(nd.pos, "closures are not supported: the lambda uses '%s', a variable of the enclosing function or comprehension (a lambda may only use its own parameters, module-level names and builtins)", intern_get(nd.a))
			}
		}
	case .Unary, .Attribute:
		ck_closure_walk(nd.a, bound)
	case .Walrus:
		ck_closure_walk(nd.b, bound)
	case .Binary, .Bool_Op, .Subscript:
		ck_closure_walk(nd.a, bound)
		ck_closure_walk(nd.b, bound)
	case .Compare:
		ck_closure_walk(nd.a, bound)
		ops := list_get(nd.b)
		for i := 1; i < len(ops); i += 2 {
			ck_closure_walk(ops[i], bound)
		}
	case .If_Exp, .Slice:
		ck_closure_walk(nd.a, bound)
		ck_closure_walk(nd.b, bound)
		ck_closure_walk(nd.c, bound)
	case .Call:
		ck_closure_walk(nd.a, bound)
		for arg in list_get(nd.b) {
			ck_closure_walk(arg, bound)
		}
		keywords := list_get(nd.c)
		for i := 1; i < len(keywords); i += 2 {
			ck_closure_walk(keywords[i], bound)
		}
	case .List_Display, .Tuple_Display, .Dict_Display:
		for element in list_get(nd.a) {
			ck_closure_walk(element, bound)
		}
	case .Lambda:
		params := list_get(nd.a)
		for i := 0; i + 2 < len(params); i += 3 {
			bound^[params[i]] = true
		}
		ck_closure_walk(nd.b, bound)
	case .List_Comp, .Gen_Exp:
		for clause in list_get(nd.b) {
			bound^[nodes[nodes[clause].a].a] = true
		}
		for clause in list_get(nd.b) {
			ck_closure_walk(nodes[clause].b, bound)
			for condition in list_get(nodes[clause].c) {
				ck_closure_walk(condition, bound)
			}
		}
		ck_closure_walk(nd.a, bound)
	}
}
ck_builtin_value_lambda :: proc(n: u32) -> bool {
	switch intern_get(nodes[n].a) {
	case "globals":
		return ck_value_lambda(n, 0)
	case "print":
		// `lambda *__canopy_bv0, sep=" ", end="\n", file=None, flush=False: print(*__canopy_bv0, sep=sep, end=end, file=file, flush=flush)`
		nd := nodes[n]
		args_nm := intern("__canopy_bv0")
		sep_nm := u32(Name_Id.Sep)
		end_nm := u32(Name_Id.End)
		file_nm := intern("file")
		flush_nm := intern("flush")
		sep_def := node_add(Node{kind = .Param_Default, pos = nd.pos, b = node_add(Node{kind = .Str_Lit, pos = nd.pos, a = intern(" ")}), c = PF_KWONLY})
		end_def := node_add(Node{kind = .Param_Default, pos = nd.pos, b = node_add(Node{kind = .Str_Lit, pos = nd.pos, a = intern("\n")}), c = PF_KWONLY})
		file_def := node_add(Node{kind = .Param_Default, pos = nd.pos, b = node_add(Node{kind = .None_Lit, pos = nd.pos}), c = PF_KWONLY})
		flush_def := node_add(Node{kind = .Param_Default, pos = nd.pos, b = node_add(Node{kind = .Bool_Lit, pos = nd.pos, a = 0}), c = PF_KWONLY})
		va_word := node_add(Node{kind = .Param_Default, pos = nd.pos, a = node_add(Node{kind = .Name, pos = nd.pos, a = intern("tuple")}), c = PF_VARARGS})
		params := list_add([]u32{
			sep_nm, sep_def, 0,
			end_nm, end_def, 0,
			file_nm, file_def, 0,
			flush_nm, flush_def, 0,
			args_nm, va_word, 0,
		})
		star := node_add(Node{kind = .Starred, pos = nd.pos, a = node_add(Node{kind = .Name, pos = nd.pos, a = args_nm})})
		kws := list_add([]u32{
			sep_nm, node_add(Node{kind = .Name, pos = nd.pos, a = sep_nm}),
			end_nm, node_add(Node{kind = .Name, pos = nd.pos, a = end_nm}),
			file_nm, node_add(Node{kind = .Name, pos = nd.pos, a = file_nm}),
			flush_nm, node_add(Node{kind = .Name, pos = nd.pos, a = flush_nm}),
		})
		callee := node_add(nd)
		call := node_add(Node{kind = .Call, pos = nd.pos, a = callee, b = list_add([]u32{star}), c = kws})
		nodes[n] = Node{kind = .Lambda, pos = nd.pos, a = params, b = call}
		return true
	case "repr", "len", "abs", "ord", "chr", "id", "hash", "callable", "iter", "bin", "oct", "hex", "ascii", "dir", "all", "any", "reversed", "next", "vars":
		return ck_value_lambda(n, 1)
	case "zip":
		return ck_value_lambda(n, 2)
	case "getattr", "hasattr", "isinstance", "issubclass", "divmod", "pow", "delattr", "map", "filter":
		return ck_value_lambda(n, 2)
	case "setattr":
		return ck_value_lambda(n, 3)
	case "sum", "enumerate":
		// `lambda __canopy_bv0, start=0: fn(__canopy_bv0, start)`
		nd := nodes[n]
		x_nm := intern("__canopy_bv0")
		s_nm := intern("start")
		s_def := node_add(Node{kind = .Param_Default, pos = nd.pos, b = node_add(Node{kind = .Int_Lit, pos = nd.pos, a = 0})})
		params := list_add([]u32{x_nm, 0, 0, s_nm, s_def, 0})
		call := node_add(Node{kind = .Call, pos = nd.pos, a = node_add(nd), b = list_add([]u32{node_add(Node{kind = .Name, pos = nd.pos, a = x_nm}), node_add(Node{kind = .Name, pos = nd.pos, a = s_nm})})})
		nodes[n] = Node{kind = .Lambda, pos = nd.pos, a = params, b = call}
		return true
	case "format":
		// `lambda __canopy_bv0, __canopy_bv1="": format(__canopy_bv0, __canopy_bv1)`
		nd := nodes[n]
		x_nm := intern("__canopy_bv0")
		s_nm := intern("__canopy_bv1")
		s_def := node_add(Node{kind = .Param_Default, pos = nd.pos, b = node_add(Node{kind = .Str_Lit, pos = nd.pos, a = intern("")})})
		params := list_add([]u32{x_nm, 0, 0, s_nm, s_def, 0})
		call := node_add(Node{kind = .Call, pos = nd.pos, a = node_add(nd), b = list_add([]u32{node_add(Node{kind = .Name, pos = nd.pos, a = x_nm}), node_add(Node{kind = .Name, pos = nd.pos, a = s_nm})})})
		nodes[n] = Node{kind = .Lambda, pos = nd.pos, a = params, b = call}
		return true
	case "sorted":
		// `lambda __canopy_bv0, *, key=None, reverse=False: sorted(__canopy_bv0, key=key, reverse=reverse)`
		nd := nodes[n]
		x_nm := intern("__canopy_bv0")
		k_nm := intern("key")
		r_nm := intern("reverse")
		k_def := node_add(Node{kind = .Param_Default, pos = nd.pos, b = node_add(Node{kind = .None_Lit, pos = nd.pos}), c = PF_KWONLY})
		r_def := node_add(Node{kind = .Param_Default, pos = nd.pos, b = node_add(Node{kind = .Bool_Lit, pos = nd.pos, a = 0}), c = PF_KWONLY})
		params := list_add([]u32{x_nm, 0, 0, k_nm, k_def, 0, r_nm, r_def, 0})
		kws := list_add([]u32{k_nm, node_add(Node{kind = .Name, pos = nd.pos, a = k_nm}), r_nm, node_add(Node{kind = .Name, pos = nd.pos, a = r_nm})})
		call := node_add(Node{kind = .Call, pos = nd.pos, a = node_add(nd), b = list_add([]u32{node_add(Node{kind = .Name, pos = nd.pos, a = x_nm})}), c = kws})
		nodes[n] = Node{kind = .Lambda, pos = nd.pos, a = params, b = call}
		return true
	}
	return false
}

ck_value_lambda :: proc(n: u32, arity: int) -> bool {
	nd := nodes[n]
	params := make([dynamic]u32, 0, 6, context.temp_allocator)
	args := make([dynamic]u32, 0, 2, context.temp_allocator)
	for i in 0 ..< arity {
		pname := intern(fmt.tprintf("__canopy_bv%d", i))
		append(&params, pname, 0, 0)
		append(&args, node_add(Node{kind = .Name, pos = nd.pos, a = pname}))
	}
	callee := node_add(nd)
	call := node_add(Node{kind = .Call, pos = nd.pos, a = callee, b = list_add(args[:])})
	nodes[n] = Node{kind = .Lambda, pos = nd.pos, a = list_add(params[:]), b = call}
	return true
}

// A function of the math module that a CPython Lib module reads as a value (random.py: `floor = _floor`) is read as `lambda x: name(x)`.
ck_math_value_lambda :: proc(n: u32, fn: Math_Fn) -> bool {
	#partial switch fn {
	case .Pow, .Atan2, .Copysign, .Fmod, .Ldexp, .Comb, .Dist:
		return ck_value_lambda(n, 2)
	case .Sqrt, .Floor, .Ceil, .Trunc, .Fabs, .Exp, .Log2, .Log10, .Sin, .Cos, .Tan, .Sinh, .Cosh, .Tanh, .Asin, .Acos, .Atan,
	     .Degrees, .Radians, .Isnan, .Isinf, .Isfinite, .Modf, .Frexp, .Isqrt, .Factorial, .Fsum, .Lgamma, .Ulp:
		return ck_value_lambda(n, 1)
	case .Log:
		// `lambda x, base=None: log(x) if base is None else log(x, base)`
		nd := nodes[n]
		x_nm := intern("__canopy_bv0")
		b_nm := intern("__canopy_bv1")
		none_lit := node_add(Node{kind = .None_Lit, pos = nd.pos})
		pdef := node_add(Node{kind = .Param_Default, pos = nd.pos, b = none_lit})
		params := list_add([]u32{x_nm, 0, 0, b_nm, pdef, 0})
		c1 := node_add(Node{kind = .Call, pos = nd.pos, a = node_add(nd), b = list_add([]u32{node_add(Node{kind = .Name, pos = nd.pos, a = x_nm})})})
		c2 := node_add(Node{kind = .Call, pos = nd.pos, a = node_add(nd), b = list_add([]u32{node_add(Node{kind = .Name, pos = nd.pos, a = x_nm}), node_add(Node{kind = .Name, pos = nd.pos, a = b_nm})})})
		cond := node_add(Node{kind = .Compare, pos = nd.pos, a = node_add(Node{kind = .Name, pos = nd.pos, a = b_nm}), b = list_add([]u32{u32(Op.Is), node_add(Node{kind = .None_Lit, pos = nd.pos})})})
		body := node_add(Node{kind = .If_Exp, pos = nd.pos, a = cond, b = c1, c = c2})
		nodes[n] = Node{kind = .Lambda, pos = nd.pos, a = params, b = body}
		return true
	case .Gcd, .Lcm, .Hypot:
		// `lambda *__canopy_bv0: fn(*__canopy_bv0)`
		nd := nodes[n]
		args_nm := intern("__canopy_bv0")
		va_word := node_add(Node{kind = .Param_Default, pos = nd.pos, a = node_add(Node{kind = .Name, pos = nd.pos, a = intern("tuple")}), c = PF_VARARGS})
		params := list_add([]u32{args_nm, va_word, 0})
		star := node_add(Node{kind = .Starred, pos = nd.pos, a = node_add(Node{kind = .Name, pos = nd.pos, a = args_nm})})
		call := node_add(Node{kind = .Call, pos = nd.pos, a = node_add(nd), b = list_add([]u32{star})})
		nodes[n] = Node{kind = .Lambda, pos = nd.pos, a = params, b = call}
		return true
	case .Perm:
		// `lambda x, k=None: perm(x) if k is None else perm(x, k)`
		nd := nodes[n]
		x_nm := intern("__canopy_bv0")
		k_nm := intern("__canopy_bv1")
		none_lit := node_add(Node{kind = .None_Lit, pos = nd.pos})
		pdef := node_add(Node{kind = .Param_Default, pos = nd.pos, b = none_lit})
		params := list_add([]u32{x_nm, 0, 0, k_nm, pdef, 0})
		c1 := node_add(Node{kind = .Call, pos = nd.pos, a = node_add(nd), b = list_add([]u32{node_add(Node{kind = .Name, pos = nd.pos, a = x_nm})})})
		c2 := node_add(Node{kind = .Call, pos = nd.pos, a = node_add(nd), b = list_add([]u32{node_add(Node{kind = .Name, pos = nd.pos, a = x_nm}), node_add(Node{kind = .Name, pos = nd.pos, a = k_nm})})})
		cond := node_add(Node{kind = .Compare, pos = nd.pos, a = node_add(Node{kind = .Name, pos = nd.pos, a = k_nm}), b = list_add([]u32{u32(Op.Is), node_add(Node{kind = .None_Lit, pos = nd.pos})})})
		body := node_add(Node{kind = .If_Exp, pos = nd.pos, a = cond, b = c1, c = c2})
		nodes[n] = Node{kind = .Lambda, pos = nd.pos, a = params, b = body}
		return true
	case .Prod:
		// `lambda x, *, start=1: prod(x, start=start)`
		nd := nodes[n]
		x_nm := intern("__canopy_bv0")
		s_nm := intern("start")
		s_def := node_add(Node{kind = .Param_Default, pos = nd.pos, b = node_add(Node{kind = .Int_Lit, pos = nd.pos, a = 1}), c = PF_KWONLY})
		params := list_add([]u32{x_nm, 0, 0, s_nm, s_def, 0})
		kws := list_add([]u32{s_nm, node_add(Node{kind = .Name, pos = nd.pos, a = s_nm})})
		call := node_add(Node{kind = .Call, pos = nd.pos, a = node_add(nd), b = list_add([]u32{node_add(Node{kind = .Name, pos = nd.pos, a = x_nm})}), c = kws})
		nodes[n] = Node{kind = .Lambda, pos = nd.pos, a = params, b = call}
		return true
	}
	return false
}

// `lambda params: body`: an anonymous module-level function with one instance (every parameter Value). The expression
// itself is a function value of type Value; Lambda.c = the symbol of the instance.
ck_lambda :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	ti, known := ck_lambda_tmpl[n]
	if !known {
		ret := node_add(Node{kind = .Return, pos = nodes[nd.b].pos, a = nd.b})
		made := node_add(Node{kind = .Func_Def, pos = nd.pos, a = intern("<lambda>"), b = nd.a, c = list_add([]u32{ret})})
		ti = ck_new_tmpl(made, n)
	}
	bound := make(map[u32]bool, 8, context.temp_allocator)
	params := list_get(nd.a)
	for i := 0; i + 2 < len(params); i += 3 {
		bound[params[i]] = true
	}
	ck_closure_walk(nd.b, &bound)
	ck_check_params(ck_tmpls[ti].node)
	ck_tmpls[ti].top_pos = ck_top_pos
	ck_tmpls[ti].top_order = ck_order_pos(ck_top_pos)
	idx := ck_tmpl_dyn_inst(ti)
	ck_funcs[ck_func_of[ck_insts[idx].sym]].top_order = ck_tmpls[ti].top_order
	ck_esc_add(ti)
	nodes[n].c = ck_insts[idx].sym
	return TY_VALUE
}

ck_dynamic_call :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	if nodes[nd.a].kind == .Attribute {
		ck_method_value_node = nd.a
	}
	ct := ck_expr(nd.a, false)
	ck_method_value_node = 0
	nodes[n].builtin = .None
	nodes[n].d = u32(Method.Call_Value)
	for arg in list_get(nd.b) {
		if nodes[arg].kind == .Starred {
			// `*xs`: the operand is checked, the Starred node itself is never an expression value
			ck_expr(nodes[arg].a, false)
			nodes[arg].type = TY_VALUE
		} else {
			ck_expr(arg, false)
		}
	}
	kws := list_get(nd.c)
	for k := 1; k < len(kws); k += 2 {
		ck_expr(kws[k], false)
	}
	if ct != TY_INVALID && ct != TY_VALUE && types[ct].kind != .Class_Obj {
		if types[ct].kind == .None && ld_pos_is_lib_or_tp(nd.pos) {
			return TY_VALUE
		}
		return ck_terr(nd.pos, "'%s' object is not callable", ck_pyname(ct))
	}
	if ck_cur_func != 0 {
		ck_funcs[ck_cur_fi].dyn_calls = true
	} else if !ck_flow.dead {
		ck_record_site(nd.pos, 0, true)
	}
	return TY_VALUE
}

// A call with `*xs` or `**d`: it goes through the function value (the runtime binds the arguments).
ck_call_is_ex :: proc(nd: Node) -> bool {
	for a in list_get(nd.b) {
		if nodes[a].kind == .Starred {
			return true
		}
	}
	kws := list_get(nd.c)
	for k := 0; k + 1 < len(kws); k += 2 {
		if kws[k] == 0 {
			return true
		}
	}
	return false
}

// Containers and Values: operators with such an operand are dynamic.
ck_is_dyn :: proc(t: Type_Id) -> bool {
	#partial switch types[t].kind {
	case .Value, .List, .Dict, .Tuple, .Instance, .Class_Obj:
		return true
	}
	return false
}

// int, bool, or a Num without the float tag: usable as a sequence index or a repeat count.
ck_is_index :: proc(t: Type_Id) -> bool {
	m := ck_mask(t)
	return m != 0 && m & NUM_FLOAT == 0
}

// The name of a type in Python error messages.
ck_pyname :: proc(t: Type_Id) -> string {
	if t == TY_NONE {
		return "NoneType"
	}
	return type_name(t)
}

// The constant name `type(x).__name__` has for a plain static type, "" when it is only known at run time.
ck_static_type_name :: proc(t: Type_Id) -> string {
	if types[t].kind == .Instance {
		return intern_get(classes[types[t].a].display_name)
	}
	switch t {
	case TY_INT:
		return "int"
	case TY_FLOAT:
		return "float"
	case TY_BOOL:
		return "bool"
	case TY_STR:
		return "str"
	case TY_NONE:
		return "NoneType"
	case TY_LIST:
		return "list"
	case TY_DICT:
		return "dict"
	case TY_TUPLE:
		return "tuple"
	}
	return ""
}

// An unannotated variable receives a value of type `vt`: its type becomes the join.
ck_widen :: proc(sym: u32, vt: Type_Id) {
	cur := symbols[sym].type
	joined := ck_vjoin(cur, vt)
	if joined == cur {
		return
	}
	symbols[sym].type = joined
	key := ck_key(symbols[sym].func, symbols[sym].name)
	if ck_var_types[key] != joined {
		ck_var_types[key] = joined
		ck_changed = true
	}
}

// Can a value of type `vt` be stored in a slot of type `st`? `allowed` is the tag mask a declared slot may
// grow to (0 for a slot that never holds a Num). `grow` is the new mask of the slot when the value needs tags
// the slot does not have yet (0: no change).
ck_slot_store :: proc(st: Type_Id, vt: Type_Id, allowed: u32) -> (ok: bool, grow: u32) {
	if st == vt || vt == TY_INVALID || st == TY_INVALID || st == TY_VALUE {
		return true, 0
	}
	if vt == TY_VALUE {
		// Unboxed at run time with a tag check. A numeric slot grows to every tag it may legally hold
		// (an int slot may hold a bool, a float slot an int or a bool).
		if allowed != 0 {
			wide := ck_mask(st) | allowed
			if wide != ck_mask(st) {
				return true, wide
			}
		}
		return true, 0
	}
	sm := ck_mask(st)
	vm := ck_mask(vt)
	if sm == 0 || vm == 0 {
		return false, 0
	}
	if allowed == 0 {
		return vm & ~sm == 0 || !ck_strict, 0
	}
	if vm & ~allowed != 0 {
		return false, 0
	}
	if vm & ~sm == 0 {
		return true, 0
	}
	return true, sm | vm
}

// A declared variable or parameter grows to the tag mask `mask`.
ck_grow_sym :: proc(sym: u32, mask: u32) {
	slot := ck_slot_of[sym]
	ck_slot_masks[slot.key] = mask
	t := type_num(mask)
	symbols[sym].type = t
	ck_changed = true
	if symbols[sym].kind == .Param {
		fn := ck_funcs[ck_cur_fi]
		params := list_get(nodes[fn.node].b)
		ptypes := list_get(types[symbols[fn.sym].type].b)
		for i in 0 ..< len(ptypes) {
			if params[3 * i + 2] == sym {
				ptypes[i] = t
			}
		}
	}
}

// The return slot of the function being checked grows to the tag mask `mask`.
ck_grow_ret :: proc(mask: u32) {
	fn := ck_funcs[ck_cur_fi]
	ck_slot_masks[ck_key(fn.node, 0)] = mask
	t := type_num(mask)
	types[symbols[fn.sym].type].a = t
	ck_cur_ret = t
	ck_changed = true
}

// An annotated variable/parameter whose value contradicts its annotation becomes a tagged Value:
// runtime behavior is CPython's (annotations are ignored), with no checked unbox anywhere.
ck_force_value_sym :: proc(sym: u32) {
	if symbols[sym].type == TY_VALUE {
		return
	}
	symbols[sym].type = TY_VALUE
	ck_changed = true
	if symbols[sym].kind == .Param {
		fn := ck_funcs[ck_cur_fi]
		ck_value_params[ck_key(fn.node, symbols[sym].name)] = true
		params := list_get(nodes[fn.node].b)
		ptypes := list_get(types[symbols[fn.sym].type].b)
		for i in 0 ..< len(ptypes) {
			if params[3 * i + 2] == sym {
				ptypes[i] = TY_VALUE
			}
		}
	} else {
		ck_value_vars[ck_key(symbols[sym].func, symbols[sym].name)] = true
	}
}

// A declared return slot that receives a contradicting value becomes a Value return.
ck_force_ret_value :: proc() {
	fn := ck_funcs[ck_cur_fi]
	key := ck_key(fn.node, 0)
	if !ck_value_rets[key] {
		ck_value_rets[key] = true
		ck_changed = true
	}
	if ck_cur_ret != TY_VALUE {
		ck_cur_ret = TY_VALUE
		types[symbols[fn.sym].type].a = TY_VALUE
		ck_funcs[ck_cur_fi].ret_allowed = 0
		ck_changed = true
	}
}

// Is `sym` a `*args` or `**kwargs` parameter of the current function?
ck_is_special_param :: proc(sym: u32) -> bool {
	if symbols[sym].kind != .Param || ck_cur_func == 0 {
		return false
	}
	params := list_get(nodes[ck_cur_func].b)
	for i := 0; i + 2 < len(params); i += 3 {
		if params[i + 2] == sym {
			return param_special(params[i + 1])
		}
	}
	return false
}

// Store a value of type `vt` into the declared variable `sym`.
ck_store_check :: proc(sym: u32, vt: Type_Id, pos: u32) {
	have := symbols[sym].type
	if have == vt || vt == TY_INVALID || have == TY_VALUE {
		return
	}
	if vt == TY_VALUE && (w_plan_var_width[pos] || ck_is_special_param(sym)) {
		ck_force_value_sym(sym)
		return
	}
	slot := ck_slot_of[sym]
	stored, grow := ck_slot_store(have, vt, slot.allowed)
	if !stored {
		ck_force_value_sym(sym)
		return
	}
	if grow != 0 {
		ck_grow_sym(sym, grow)
	}
}


// The common type of two operands that must agree (if-expression branches, and/or, min/max): the same
// type, or any two numeric types, which join into a Num holding the union of their tags.
ck_join :: proc(a, b: Type_Id) -> (Type_Id, bool) {
	if a == b {
		return a, true
	}
	am := ck_mask(a)
	bm := ck_mask(b)
	if CK_MIX_NUMERIC_JOIN && am != 0 && bm != 0 {
		return type_num(am | bm), true
	}
	return TY_INVALID, false
}

// The tag mask of a numeric type (bool, int, float, or a Num type); 0 for str, None and functions.
ck_mask :: proc(t: Type_Id) -> u32 {
	switch t {
	case TY_BOOL:
		return NUM_BOOL
	case TY_INT:
		return NUM_INT
	case TY_FLOAT:
		return NUM_FLOAT
	}
	if types[t].kind == .Num {
		if types[t].a == 0 {
			return NUM_INT | NUM_FLOAT
		}
		return types[t].a
	}
	return 0
}

// The tags a slot declared with type `declared` may come to hold (0: a slot that always keeps its type).
ck_allowed :: proc(declared: Type_Id) -> u32 {
	switch declared {
	case TY_BOOL:
		return NUM_BOOL
	case TY_INT:
		return NUM_INT | NUM_BOOL
	case TY_FLOAT:
		return NUM_FLOAT | NUM_INT | NUM_BOOL
	}
	return 0
}

// The type of a declared slot given what earlier rounds found can reach it.
ck_slot_type :: proc(declared: Type_Id, key: u64) -> Type_Id {
	allowed := ck_allowed(declared)
	if allowed == 0 {
		return declared
	}
	return type_num(ck_mask(declared) | (ck_slot_masks[key] & allowed))
}

// The tags of -x / +x / abs(x): a bool becomes an int.
ck_neg_mask :: proc(m: u32) -> u32 {
	if m & NUM_BOOL != 0 {
		return (m & ~NUM_BOOL) | NUM_INT
	}
	return m
}

// The tags of `a + b`, `a - b`, `a * b`, `a // b`, `a % b`, `a ** b`: float when an operand may be a float,
// int when both operands may be ints (a bool counts as an int).
ck_arith_mask :: proc(am, bm: u32) -> u32 {
	ints := NUM_INT | NUM_BOOL
	result: u32
	if am & NUM_FLOAT != 0 || bm & NUM_FLOAT != 0 {
		result |= NUM_FLOAT
	}
	if am & ints != 0 && bm & ints != 0 {
		result |= NUM_INT
	}
	return result
}

// ---------------------------------------------------------------------------
// Pass 1: module-level function signatures
// ---------------------------------------------------------------------------

// `Union` / `Optional` are only valid after `from typing import ...`.
ck_typing_check :: proc(name_node: Node) {
	pos, imported := ck_typing[name_node.a]
	if !imported || pos > name_node.pos {
		text := intern_get(name_node.a)
		fatal(name_node.pos, "name '%s' is not defined: add 'from typing import Union, Optional' before using it in an annotation", text)
	}
}

// `list[X]`, `dict[K, V]`, `tuple[...]`, `Union[...]`, `Optional[X]`: the type arguments are checked and then ignored.
ck_annotation_sub :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	obj := nodes[nd.a]
	dyn_typing := ld_typing_loaded || ld_pos_is_lib_or_tp(nd.pos)
	if obj.kind != .Name {
		if dyn_typing {
			return TY_VALUE
		}
		if obj.kind == .Attribute && nodes[obj.a].kind == .Name {
			fatal(nd.pos, "unsupported type annotation '%s.%s[...]': module attributes are not supported (import of '%s' is not supported; write 'from typing import Union, Optional')", intern_get(nodes[obj.a].a), intern_get(obj.b), intern_get(nodes[obj.a].a))
		}
		fatal(nd.pos, "unsupported type annotation: only int, float, bool, str, None, list, dict, tuple, Union[...], Optional[...] and X | Y are supported types")
	}
	args: []u32
	if nodes[nd.b].kind == .Tuple_Display {
		args = list_get(nodes[nd.b].a)
	} else {
		one := make([]u32, 1, context.temp_allocator)
		one[0] = nd.b
		args = one
	}
	count := len(args)
	result := TY_INVALID
	if obj.a == ck_nm.list {
		if count != 1 {
			fatal(nd.pos, "list[...] takes exactly one type argument")
		}
		result = TY_LIST
	} else if obj.a == ck_nm.dict {
		if count != 2 {
			fatal(nd.pos, "dict[...] takes exactly two type arguments (key and value)")
		}
		result = TY_DICT
	} else if obj.a == ck_nm.set_ || obj.a == ck_nm.frozenset_ {
		if count != 1 {
			fatal(nd.pos, "%s[...] takes exactly one type argument", intern_get(obj.a))
		}
		result = TY_SET
	} else if obj.a == ck_nm.tuple {
		if count < 1 {
			fatal(nd.pos, "tuple[...] needs at least one type argument")
		}
		result = TY_TUPLE
	} else if obj.a == ck_nm.union_ {
		if !dyn_typing {
			ck_typing_check(obj)
		}
		if count < 1 {
			fatal(nd.pos, "Union[...] needs at least one type argument")
		}
		result = TY_VALUE
	} else if obj.a == ck_nm.optional {
		if !dyn_typing {
			ck_typing_check(obj)
		}
		if count != 1 {
			fatal(nd.pos, "Optional[...] takes exactly one type argument")
		}
		result = TY_VALUE
	} else if intern_get(obj.a) == "type" {
		if count != 1 {
			fatal(nd.pos, "type[...] takes exactly one type argument")
		}
		result = TY_VALUE
	} else if dyn_typing {
		return TY_VALUE
	} else {
		fatal(nd.pos, "unsupported type annotation '%s[...]': only int, float, bool, str, None, list, dict, tuple, Union[...], Optional[...] and X | Y are supported types", intern_get(obj.a))
	}
	nodes[nd.a].type = TY_INVALID
	nodes[nd.a].b, _ = ck_glob_get(obj.a)
	for arg in args {
		ck_annotation(arg)
	}
	return result
}

// A type expression in a PEP 604 union outside an annotation (`t = int | str`). canopy has no
// types.UnionType, so reject it with a clear error instead of evaluating a type name as a value.
ck_pep604_type_expr :: proc(n: u32) -> bool {
	nd := nodes[n]
	#partial switch nd.kind {
	case .None_Lit:
		return true
	case .Name:
		#partial switch Name_Id(nd.a) {
		case .Int, .Float, .Bool, .Str:
			return true
		}
		if nd.a == ck_nm.list || nd.a == ck_nm.dict || nd.a == ck_nm.tuple || nd.a == ck_nm.set_ ||
		   nd.a == ck_nm.frozenset_ || intern_get(nd.a) == "type" {
			return true
		}
		_, is_class := ck_class_ids[nd.a]
		return is_class
	case .Subscript:
		return ck_pep604_type_expr(nd.a)
	case .Binary:
		return nd.op == .Bit_Or && (ck_pep604_type_expr(nd.a) || ck_pep604_type_expr(nd.b))
	}
	return false
}

ck_annotation :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	result := TY_INVALID
	dyn_typing := ld_typing_loaded || ld_pos_is_lib_or_tp(nd.pos)
	#partial switch nd.kind {
	case .None_Lit:
		result = TY_NONE
	case .Name:
		#partial switch Name_Id(nd.a) {
		case .Int:
			result = TY_INT
		case .Float:
			result = TY_FLOAT
		case .Bool:
			result = TY_BOOL
		case .Str:
			result = TY_STR
		}
		if result == TY_INVALID {
			if nd.a == ck_nm.list {
				result = TY_LIST
			} else if nd.a == ck_nm.dict {
				result = TY_DICT
			} else if nd.a == ck_nm.tuple {
				result = TY_TUPLE
			} else if nd.a == ck_nm.set_ || nd.a == ck_nm.frozenset_ {
				result = TY_SET
			} else if intern_get(nd.a) == "complex" {
				result = TY_COMPLEX
			} else if cid, is_class := ck_class_ids[nd.a]; is_class {
				result = classes[cid].inst_type
			} else if ck_is_exc_name(intern_get(nd.a)) || intern_get(nd.a) == "object" || intern_get(nd.a) == "type" || intern_get(nd.a) == "bytes" || intern_get(nd.a) == "bytearray" || intern_get(nd.a) == "memoryview" {
				result = TY_VALUE
			} else if nd.a == ck_nm.union_ || nd.a == ck_nm.optional {
				if dyn_typing {
					result = TY_VALUE
				} else {
					ck_typing_check(nd)
					fatal(nd.pos, "'%s' must be subscripted in an annotation: write %s[...]", intern_get(nd.a), intern_get(nd.a))
				}
			}
		}
	case .Subscript:
		result = ck_annotation_sub(n)
	case .Binary:
		if nd.op == .Bit_Or {
			ck_annotation(nd.a)
			ck_annotation(nd.b)
			result = TY_VALUE
		}
	case .Str_Lit:
		if dyn_typing {
			result = TY_VALUE
		} else {
		fatal(nd.pos, "unsupported type annotation: string annotations are not supported")
		}
	}
	if result == TY_INVALID {
		if dyn_typing {
			nodes[n].type = TY_VALUE
			return TY_VALUE
		}
		if nd.kind == .Name {
			fatal(nd.pos, "unsupported type annotation '%s': only int, float, bool, str, None, list, dict, tuple, Union[...], Optional[...] and X | Y are supported types", intern_get(nd.a))
		}
		fatal(nd.pos, "unsupported type annotation: only int, float, bool, str, None, list, dict, tuple, Union[...], Optional[...] and X | Y are supported types")
	}
	nodes[n].type = result
	if nd.kind == .Name {
		nodes[n].b, _ = ck_glob_get(nd.a)
	}
	return result
}

ck_bind_from_import :: proc(name_id: u32, bound: u32, pos: u32) {
	if cid, ok := math_const_from_name(name_id); ok {
		sym := sym_add(Symbol{name = bound, kind = .Builtin, builtin = .Math_Const, node = u32(cid), type = TY_FLOAT})
		ck_glob_set(bound, sym)
		if _, seen := ck_from_pos[bound]; !seen {
			ck_from_pos[bound] = pos
		}
		return
	}
	if fn, ok := math_fn_from_name(name_id); ok {
		sym := sym_add(Symbol{name = bound, kind = .Builtin, builtin = .Math_Fn, node = u32(fn)})
		ck_glob_set(bound, sym)
		if _, seen := ck_from_pos[bound]; !seen {
			ck_from_pos[bound] = pos
		}
		return
	}
	fatal(pos, "import of 'math.%s' is not supported: module 'math' has no supported name '%s'", intern_get(name_id), intern_get(name_id))
}

// Milestone 4 imports: math, sys.argv, typing (Union/Optional) and user modules.
// Every other import is a compile error naming the module.
ck_collect_imports :: proc() {
	native_install_hidden()
	for stmt in list_get(nodes[module_root].a) {
		nd := nodes[stmt]
		#partial switch nd.kind {
		case .Import:
			words := list_get(nd.a)
			module := "?"
			if len(words) > 0 {
				module = intern_get(words[0])
			}
			if len(words) > 2 {
				fatal(nd.pos, "import of several modules in one statement ('import %s, ...') is not supported: write one import per line", module)
			}
			if len(words) < 2 {
				continue
			}
			module_id := words[0]
			alias := words[1]
			if native_module_known(module) {
				native_import(nd.pos, module_id, alias)
				continue
			}
			if module_id == ck_nm.sys {
				if alias != 0 {
					fatal(nd.pos, "import of 'sys' with an alias ('import sys as %s') is not supported: write 'import sys' and use sys.argv", intern_get(alias))
				}
				if !ck_sys_imported || (source_is_combined && unit_of_pos(ck_sys_pos) != 0 && unit_of_pos(nd.pos) == 0) {
					ck_sys_imported = true
					ck_sys_pos = nd.pos
				}
				continue
			}
			if module_id == ck_nm.typing {
				fatal(nd.pos, "import of 'typing' is not supported: only 'from typing import Union, Optional' is accepted (or use the PEP 604 spelling X | Y without an import)")
			}
			if module != "math" {
				fatal(nd.pos, "import of '%s' is not supported: module '%s' is not supported or not found (only math and .py files next to the main file can be imported)", module, module)
			}
			kind: Module_Kind = .Math
			bound := alias if alias != 0 else module_id
			if old, exists := ck_mod_aliases[bound]; exists {
				if old.kind != kind {
					fatal(nd.pos, "cannot import '%s' as '%s': that name is already an imported module", module, intern_get(bound))
				}
			} else {
				ck_check_reserved(bound, nd.pos, "import")
				ck_mod_aliases[bound] = Ck_Mod_Alias{kind = kind, pos = nd.pos}
			}
		case .Import_From:
			module := intern_get(nd.a)
			if nd.b != 0 {
				fatal(nd.pos, "import of '%s' is not supported: relative imports are not supported (level %d)", module, nd.b)
			}
			if nd.a == ck_nm.typing {
				if nd.d == 1 {
					fatal(nd.pos, "import of 'typing' is not supported with '*': write 'from typing import Union, Optional'")
				}
				names := list_get(nd.c)
				for i := 0; i + 1 < len(names); i += 2 {
					if names[i] != ck_nm.union_ && names[i] != ck_nm.optional {
						fatal(nd.pos, "import of 'typing' is not supported for '%s': only Union and Optional can be imported", intern_get(names[i]))
					}
					if names[i + 1] != 0 {
						fatal(nd.pos, "import of 'typing' is not supported with an alias ('as'): write 'from typing import Union, Optional'")
					}
					if _, seen := ck_typing[names[i]]; !seen {
						ck_typing[names[i]] = nd.pos
					}
				}
				continue
			}
			if nd.a == ck_nm.sys {
				fatal(nd.pos, "'from sys import ...' is not supported: write 'import sys' and use sys.argv[1:] (only 'import sys' with sys.argv is accepted)")
			}
			if module != "math" {
				fatal(nd.pos, "import of '%s' is not supported: module '%s' is not supported or not found (only math and .py files next to the main file can be imported)", module, module)
			}
			if nd.d == 1 {
				for nm in ld_public_names() {
					id := intern(nm)
					ck_bind_from_import(id, id, nd.pos)
				}
				continue
			}
			names := list_get(nd.c)
			for i := 0; i + 1 < len(names); i += 2 {
				bound := names[i + 1] if names[i + 1] != 0 else names[i]
				if _, exists := ck_from_pos[bound]; !exists {
					ck_check_reserved(bound, nd.pos, "import")
				}
				ck_bind_from_import(names[i], bound, nd.pos)
			}
		}
	}
	ck_build_name_flags()
}
// SYS.ARGV. `import sys` (the plain form, at module level, once or more) makes the name `sys` the imported module. The only thing the
// module offers is `sys.argv`, and it is NOT a first-class value: element 0 of argv is the script path in CPython (`python3 f.py`) but
// the executable path in the compiled binary, so anything that can show the text or the position of element 0 cannot match. The
// accepted forms are exactly these three, in a load context (`ck_argv_allowed` is how the parent form lets the Attribute node through):
//   len(sys.argv)                       -> int (argc)
//   sys.argv[k]                         -> Value, k a literal int >= 1 (IndexError like a list)
//   sys.argv[k:], sys.argv[k:u], sys.argv[k:u:s]   -> list (a fresh list), k a literal int >= 1, s absent or a literal int >= 1, u any int
// Every other use (a bare `sys.argv`, argv[0], a computed or negative index, a slice that can contain index 0, any other attribute of
// sys, a call, `from sys import ...`, `import sys as s`, assigning to `sys` or to its attributes) is a compile error. The accepted
// Attribute node gets `d = ATTR_SYS_ARGV` and type list; the emitter writes it as the C global `rt_argv`.
ck_sys_imported: bool // `import sys` seen at module level in this round
ck_sys_pos:      u32 // byte position of the first `import sys`; every use must come after it
ck_argv_allowed: u32 // the `sys.argv` Attribute node that its parent form has just accepted (consumed by ck_sys_attr)

// The Name node is the module name `sys` (imported, so it can only be the module: ck_check_reserved forbids rebinding it).
ck_is_sys_name :: proc(n: u32) -> bool {
	if !ck_sys_imported || nodes[n].kind != .Name || nodes[n].a != ck_nm.sys {
		return false
	}
	for i := len(ck_comp_vars) - 1; i >= 0; i -= 1 {
		if ck_comp_vars[i][0] == ck_nm.sys {
			return false
		}
	}
	if ck_cur_func != 0 {
		if _, is_local := ck_local_get(ck_nm.sys); is_local {
			return false
		}
	}
	return true
}

// The node is `sys.argv`.
ck_is_sys_argv :: proc(n: u32) -> bool {
	nd := nodes[n]
	return nd.kind == .Attribute && nd.b == ck_nm.argv && ck_is_sys_name(nd.a)
}

// An Int_Lit node whose value is >= 1.
ck_is_pos_literal :: proc(n: u32) -> bool {
	return n != 0 && nodes[n].kind == .Int_Lit && node_i64(nodes[n]) >= 1
}
// A use of `sys` before the first `import sys` is an error in the program's own file; the positions of imported modules follow their load
// order, which says nothing about their own imports (CPython's os.py reads sys.builtin_module_names after its own `import sys`).
ck_sys_used_early :: proc(pos: u32) -> bool {
	if source_is_combined && unit_of_pos(ck_sys_pos) != 0 {
		return false
	}
	return pos < ck_sys_pos && (!source_is_combined || unit_of_pos(pos) == 0)
}

// `sys.NAME` as a load, a store target or a `del` target (called from ck_attr_access when the object is the Name sys).
ck_sys_attr :: proc(n: u32, mode: Ck_Attr_Mode) -> Type_Id {
	nd := nodes[n]
	obj := nodes[nd.a]
	allowed := ck_argv_allowed == n
	ck_argv_allowed = 0
	if ck_sys_used_early(obj.pos) {
		fatal(obj.pos, "'sys' is used before 'import sys': put the import above this use")
	}
	text := intern_get(nd.b)
	if mode != .Load {
		if ld_pos_is_lib_or_tp(nd.pos) {
			nodes[nd.a].b = 0
			nodes[nd.a].type = TY_INVALID
			nodes[n].d = ATTR_NATIVE
			nodes[n].c = ck_nm.sys
			nodes[n].e = 0
			return TY_VALUE
		}
		fatal(nd.pos, "cannot %s 'sys.%s': the sys module cannot be modified", "assign to" if mode == .Store else "delete", text)
	}
	if nd.b != ck_nm.argv {
		if ld_pos_is_lib_or_tp(nd.pos) || (native_sys_has(text) && text != "executable" && text != "path") {
			nodes[nd.a].b = 0
			nodes[nd.a].type = TY_INVALID
			nodes[n].d = ATTR_NATIVE
			nodes[n].c = ck_nm.sys
			nodes[n].e = 0
			return TY_VALUE
		}
		fatal(nd.pos, "'sys.%s' is not supported: sys offers argv (only as len(sys.argv), sys.argv[k] or sys.argv[k:...] with a literal k >= 1) and %s", text, native_sys_list())
	}
	if !allowed && !ld_pos_is_lib_or_tp(nd.pos) {
		fatal(nd.pos, "'sys.argv' cannot be used as a value: argv[0] is the script path in CPython but the executable path in the compiled binary, so only len(sys.argv), sys.argv[k] and sys.argv[k:...] with a literal k >= 1 are supported")
	}
	nodes[n].c = 0
	nodes[n].d = ATTR_SYS_ARGV
	nodes[n].e = 0
	nodes[nd.a].b = 0
	nodes[nd.a].type = TY_INVALID
	return TY_LIST
}

// `sys.argv[...]`: only a load with a literal index >= 1, or a slice with a literal lower bound >= 1 and no step or a literal step >= 1,
// never shows element 0. The slice upper bound may be anything (indices below the lower bound are never produced).
ck_sys_argv_subscript :: proc(n: u32, mode: Ck_Sub_Mode) {
	nd := nodes[n]
	if ld_pos_is_lib_or_tp(nd.pos) {
		ck_argv_allowed = nd.a
		return
	}
	if mode != .Load {
		fatal(nd.pos, "sys.argv cannot be modified (item assignment, augmented assignment, del): it is only supported as len(sys.argv), sys.argv[k] and sys.argv[k:...] with a literal k >= 1")
	}
	idx := nodes[nd.b]
	if idx.kind == .Slice {
		if !ck_is_pos_literal(idx.a) {
			fatal(idx.pos, "this slice of sys.argv can include sys.argv[0]: write sys.argv[1:] (the lower bound must be a literal int >= 1), because argv[0] is the script path in CPython but the executable path in the compiled binary")
		}
		if idx.c != 0 && !ck_is_pos_literal(idx.c) {
			fatal(nodes[idx.c].pos, "the step of a slice of sys.argv must be a literal int >= 1: a negative or computed step can reach sys.argv[0], which is the script path in CPython but the executable path in the compiled binary")
		}
	} else if !ck_is_pos_literal(nd.b) {
		fatal(nodes[nd.b].pos, "sys.argv[k] needs a literal int k >= 1: sys.argv[0] is the script path in CPython but the executable path in the compiled binary, and a computed or negative index could reach it")
	}
	ck_argv_allowed = nd.a
}

ck_collect_funcs :: proc() {
	ck_classify_slots()
	for stmt in list_get(nodes[module_root].a) {
		nd := nodes[stmt]
		if nd.kind != .Func_Def {
			continue
		}
		ck_check_reserved(nd.a, nd.pos, "define function")
		ti, known := ck_tmpl_of_node[stmt]
		if !known {
			ti = ck_new_tmpl(stmt, 0)
		}
		ck_tmpls[ti].slot = ck_slot_names[nd.a]
		if !known {
			ck_check_params(stmt)
		}
		if ck_slot_names[nd.a] {
			// a name bound more than once: one Global slot symbol of type Value; every def assigns it
			g, exists := ck_glob_get(nd.a)
			if !exists {
				g = sym_add(Symbol{name = nd.a, kind = .Global, node = stmt, type = TY_VALUE})
				ck_glob_set(nd.a, g)
			}
			ck_tmpls[ti].slot_sym = g
			ck_tmpls[ti].sym = g
			ck_tmpl_dyn_inst(ti)
		} else if !ck_tmpls[ti].generic {
			idx := ck_tmpls[ti].mono_inst
			if idx >= 0 {
				ck_activate(idx)
			} else {
				idx = ck_get_inst(ti, ck_filled_key(stmt, TY_INVALID))
				ck_tmpls[ti].mono_inst = idx
			}
			sym := ck_insts[idx].sym
			ck_tmpls[ti].sym = sym
			ck_glob_set(nd.a, sym)
		} else {
			sym := sym_add(Symbol{name = nd.a, kind = .Func, node = stmt, type = TY_INVALID})
			nodes[stmt].e = sym
			ck_sym_tmpl[sym] = ti
			ck_tmpls[ti].sym = sym
			ck_glob_set(nd.a, sym)
		}
	}
}

// ---------------------------------------------------------------------------
// Pass 2: module-level statements
// ---------------------------------------------------------------------------

ck_check_module :: proc() {
	ck_cur_func = 0
	ck_depth = 0
	ck_flow = ck_flow_new(false)
	clear(&ck_loops)
	clear(&ck_nonneg)
	stmts := list_get(nodes[module_root].a)
	for stmt, si in stmts {
		if (si & 63) == 0 && progress_stage_due() {
			progress_stage_update("%s: module statements (%d/%d)", ck_round_label(ck_progress_round), si + 1, len(stmts))
		}
		ck_top_pos = nodes[stmt].pos
		ck_stmt(stmt)
	}
	resize(&ck_mod_end_must, len(ck_flow.must))
	copy(ck_mod_end_must[:], ck_flow.must[:])
}

// In CPython Lib / third-party modules, a function may declare `global x` and assign it
// (e.g. Lib/_colorize.py's `set_theme` -> `global _theme; _theme = t`) without a top-level
// assignment. Register those globals before Pass 3 so sibling functions can read them.
ck_collect_lib_global_targets :: proc() {
	for i := ck_lib_gt_scanned; i < len(nodes); i += 1 {
		nd := nodes[i]
		if nd.kind == .Walrus && .Global_Target in nodes[nd.a].flags {
			append(&ck_lib_gt_nodes, nd.a)
			continue
		}
		if nd.kind == .Name && .Global_Target in nd.flags && ld_pos_is_lib_or_tp(nd.pos) {
			append(&ck_lib_gt_nodes, u32(i))
		}
	}
	ck_lib_gt_scanned = len(nodes)
	for i in ck_lib_gt_nodes {
		nd := nodes[i]
		if sym, found := ck_glob_get(nd.a); !found {
			nsym := sym_add(Symbol{name = nd.a, kind = .Global, node = i, type = TY_VALUE, needs_set_flag = true})
			ck_glob_set(nd.a, nsym)
		} else if !ck_bound[sym] {
			symbols[sym].needs_set_flag = true
		}
	}
}

// ---------------------------------------------------------------------------
// Pass 3: function bodies
// ---------------------------------------------------------------------------

ck_declare_local :: proc(target: u32, stmt: u32) {
	tn := nodes[target]
	if tn.kind != .Name {
		return // subscript and attribute targets bind no name
	}
	if .Global_Target in tn.flags {
		return // `global x` in this function: the name is the module variable (closures.odin marks the targets)
	}
	ck_check_reserved(tn.a, tn.pos, "assign to")
	if _, found := ck_local_get(tn.a); found {
		return
	}
	seed := ck_var_types[ck_key(ck_cur_func, tn.a)]
	ck_local_set(tn.a, sym_add(Symbol{name = tn.a, kind = .Local, func = ck_cur_func, node = stmt, type = seed}))
}

// A name assigned anywhere in a function body is local to the function.
ck_scan_locals :: proc(ref: u32) {
	for stmt in list_get(ref) {
		nd := nodes[stmt]
		ck_scan_walrus(stmt)
		#partial switch nd.kind {
		case .Assign:
			ck_declare_local(nd.a, stmt)
			for extra_target in list_get(nd.c) {
				ck_declare_local(extra_target, stmt)
			}
		case .Ann_Assign, .Aug_Assign:
			ck_declare_local(nd.a, stmt)
		case .If:
			ck_scan_locals(nd.b)
			ck_scan_locals(nd.c)
		case .While:
			ck_scan_locals(nd.b)
		case .For:
			ck_declare_local(nd.a, stmt)
			ck_scan_locals(nd.c)
		case .Try:
			for blk in ck_try_blocks(nd) {
				ck_scan_locals(blk)
			}
		}
	}
}

ck_fn_has_walrus: map[u32]bool // original Func_Def node -> whether its body contains any `.Walrus` node

Ck_Walrus_Scan_Ctx :: struct {
	fn_nodes: []u32,
	has_w:    []bool,
}

ck_stmts_have_walrus :: proc(ref: u32, tmp: ^[dynamic]u32) -> bool {
	for s in list_get(ref) {
		clear(tmp)
		walrus_stmt(s, tmp)
		if len(tmp^) > 0 {
			return true
		}
		nd := nodes[s]
		#partial switch nd.kind {
		case .If:
			if ck_stmts_have_walrus(nd.b, tmp) || ck_stmts_have_walrus(nd.c, tmp) {
				return true
			}
		case .While:
			if ck_stmts_have_walrus(nd.b, tmp) {
				return true
			}
		case .For:
			if ck_stmts_have_walrus(nd.c, tmp) {
				return true
			}
		case .Try:
			for blk in ck_try_blocks(nd) {
				if ck_stmts_have_walrus(blk, tmp) {
					return true
				}
			}
		}
	}
	return false
}

ck_walrus_scan_worker :: proc(worker_id: int, start: int, end: int, user_data: rawptr) {
	_ = worker_id
	ctx := (^Ck_Walrus_Scan_Ctx)(user_data)
	tmp := make([dynamic]u32, 0, 4, context.temp_allocator)
	for i in start ..< end {
		fn := ctx.fn_nodes[i]
		if ck_stmts_have_walrus(nodes[fn].c, &tmp) {
			ctx.has_w[i] = true
		}
	}
}

// Precompute in parallel which top-level functions and class methods actually contain a `:=` walrus
// expression so `ck_check_func` skips walrus scanning and flow cloning on functions without any.
ck_prescan_walrus_funcs :: proc() {
	clear(&ck_fn_has_walrus)
	if !have_walrus {
		return
	}
	fn_nodes := make([dynamic]u32, 0, 128, context.temp_allocator)
	for nd, ni in nodes {
		if nd.kind == .Func_Def {
			append(&fn_nodes, u32(ni))
		}
	}
	if len(fn_nodes) == 0 {
		return
	}
	has_w := make([]bool, len(fn_nodes), context.temp_allocator)
	ctx := Ck_Walrus_Scan_Ctx{fn_nodes = fn_nodes[:], has_w = has_w}
	par_for(len(fn_nodes), 64, 32, .Stage, &ctx, ck_walrus_scan_worker)
	par_reset_stage()
	for fn, i in fn_nodes {
		if has_w[i] {
			ck_fn_has_walrus[fn] = true
		}
	}
}

ck_check_func :: proc(fi: int) {
	fn := ck_funcs[fi]
	node := nodes[fn.node]
	ftype := types[symbols[fn.sym].type]
	saved_have_walrus := have_walrus
	if have_walrus {
		if fn.method != 0 {
			if !ck_fn_has_walrus[cmethods[fn.method].node] {
				have_walrus = false
			}
		} else {
			t := ck_tmpls[ck_insts[fn.inst].tmpl]
			if t.lambda_node == 0 && !ck_fn_has_walrus[t.node] {
				have_walrus = false
			}
		}
	}
	defer have_walrus = saved_have_walrus
	ck_cur_func = fn.node
	ck_cur_fi = fi
	ck_named_gen += 1
	ck_flow_base = u32(len(symbols))
	defer ck_flow_base = 0
	ck_cur_ret = ftype.a
	ck_cbody_ns_sym = 0
	ck_spec = fn.spec
	ck_has_pending = false
	if fn.method != 0 {
		ck_top_pos = nodes[classes[cmethods[fn.method].cls].node].pos
	} else {
		ck_top_pos = ck_tmpls[ck_insts[fn.inst].tmpl].top_pos
	}
	ck_depth = 0
	ck_local_cur_gen += 1
	clear(&ck_local_syms)
	ck_flow = ck_flow_new(false)
	clear(&ck_loops)
	clear(&ck_nonneg)
	if .Generator in node.flags && fn.inferred {
		ck_ret_note(TY_VALUE)
	}

	params := list_get(node.b)
	ptypes := list_get(ftype.b)
	for i in 0 ..< len(ptypes) {
		pname := params[3 * i]
		annotation, _ := param_split(params[3 * i + 1])
		sym := sym_add(Symbol{name = pname, kind = .Param, type = Type_Id(ptypes[i]), func = fn.node, node = fn.node})
		params[3 * i + 2] = sym
		ck_local_set(pname, sym)
		if annotation != 0 || (fn.method != 0 && i == 0) {
			ck_declared[sym] = true
		}
		ck_flow_set(&ck_flow, sym)
		if fn.pallowed[i] != 0 {
			ck_slot_of[sym] = Ck_Slot{key = ck_key(fn.node, pname), allowed = fn.pallowed[i]}
		}
	}
	for p_idx in 0 ..< len(ptypes) {
		if ck_has_prefix(intern_get(params[3 * p_idx]), "__canopy_ns") {
			ck_cbody_ns_sym = params[3 * p_idx + 2]
			break
		}
	}
	ck_scan_locals(node.c)
	ck_block(node.c)
	// an unannotated parameter that the body widened is passed in its widened type
	for i in 0 ..< len(ptypes) {
		annotation, _ := param_split(params[3 * i + 1])
		if annotation == 0 {
			ptypes[i] = symbols[params[3 * i + 2]].type
		}
	}
	if fn.inferred {
		if !ck_flow.dead {
			ck_ret_note(TY_NONE)
		}
	} else if ck_cur_ret != TY_NONE && ck_cur_ret != TY_VALUE && !ck_flow.dead {
		if ld_pos_is_lib_or_tp(node.pos) || ld_typing_loaded {
			ck_ret_note(TY_NONE)
		} else {
			fatal(node.pos, "missing return statement: function '%s' must return a value of type %s on every path", intern_get(node.a), type_name(ck_cur_ret))
		}
	}
	if ck_dir_funcs[fn.node] {
		for lsym in ck_local_syms {
			if symbols[lsym].kind == .Local {
				symbols[lsym].needs_set_flag = true
			}
		}
	}
	if ck_spec && ck_strict {
		// a local that only dead (pruned) code assigns still gets a type
		for i in int(ck_flow_base) ..< len(symbols) {
			if symbols[i].kind == .Local && symbols[i].func == fn.node && symbols[i].type == TY_INVALID {
				symbols[i].type = TY_VALUE
			}
		}
	}
	ck_cur_func = 0
	ck_cbody_ns_sym = 0
	ck_spec = false
}


ck_order_pos :: proc(pos: u32) -> int {
	if i, ok := ck_top_order[pos]; ok {
		return i
	}
	return int(pos)
}

// ---------------------------------------------------------------------------
// Pass 4: the module-level execution-order rule
// ---------------------------------------------------------------------------

// Where a function is made a value: the module-level statement whose code does it, and the function whose body does it (-1 at module level).
Ck_Esc :: struct {
	top:       u32,
	top_order: int, // precomputed ck_order_pos(top)
	by:        int,
	end_must:  []u64, // the symbols definitely assigned at the end of the branch of an `if` that holds the escape (nil: none known)
}

ck_esc_here :: proc() -> Ck_Esc {
	by := -1
	if ck_cur_func != 0 {
		by = ck_cur_fi
	}
	return Ck_Esc{top = ck_top_pos, top_order = ck_order_pos(ck_top_pos), by = by}
}

ck_esc_log: [dynamic][2]int // (template, index in its esc) of every escape recorded this round, in order

ck_esc_add :: proc(ti: int) {
	append(&ck_tmpls[ti].esc, ck_esc_here())
	append(&ck_esc_log, [2]int{ti, len(ck_tmpls[ti].esc) - 1})
}

// The end of a branch of an `if` at module level: the escapes recorded since `mark` happened in this branch, so a function made a value there
// runs only after the branch ran up to its end: what the branch assigns for certain is assigned then.
ck_esc_close :: proc(mark: int, flow: Ck_Flow) {
	if ck_cur_func != 0 || flow.dead {
		return
	}
	for k in mark ..< len(ck_esc_log) {
		e := &ck_tmpls[ck_esc_log[k][0]].esc[ck_esc_log[k][1]]
		merged := make([]u64, max(len(e.end_must), len(flow.must)), context.allocator)
		for i in 0 ..< len(merged) {
			a := e.end_must[i] if i < len(e.end_must) else 0
			b := flow.must[i] if i < len(flow.must) else 0
			merged[i] = a | b
		}
		e.end_must = merged
	}
}

ck_site_cond: [][]u64 // the symbols assigned whenever each function runs, for the call being checked (ck_check_calls)

// Whether the function (index in ck_funcs) can be a target of a call through a function value made at the module-level statement `site_top`:
// it is defined by then, and code that has run by then (module-level code up to the statement, a function that an earlier call or the call
// being checked runs) made it a value. Also the symbols that are assigned whenever it can run (nil: none known).
ck_escaped_by :: proc(ei: int, site_top_order: int, ran: []bool, visited: []bool) -> (bool, []u64) {
	t := ck_tmpls[ck_insts[ck_funcs[ei].inst].tmpl]
	if t.top_order > site_top_order {
		return false, nil
	}
	found := false
	cond: []u64
	for e in t.esc {
		if e.top_order <= site_top_order && (e.by < 0 || ran[e.by] || visited[e.by]) {
			ec := e.end_must
			if e.by >= 0 {
				// made a value by a function's code: it runs only when that function ran
				ec = nil
				if visited[e.by] && !ran[e.by] {
					ec = ck_site_cond[e.by]
				}
			}
			if found {
				cond = ck_cond_meet(cond, ec)
			} else {
				cond = ec
			}
			found = true
			if len(cond) == 0 {
				return true, nil
			}
		}
	}
	return found, cond
}

// The symbols that are assigned on both paths (nil when either has none known).
ck_cond_meet :: proc(a, b: []u64) -> []u64 {
	if len(a) == 0 || len(b) == 0 {
		return nil
	}
	r := make([]u64, min(len(a), len(b)), context.temp_allocator)
	for i in 0 ..< len(r) {
		r[i] = a[i] & b[i]
	}
	return r
}

ck_cond_same :: proc(a, b: []u64) -> bool {
	if len(a) != len(b) {
		return false
	}
	for i in 0 ..< len(a) {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

// Marks the function as run by the call being checked, with the symbols assigned whenever it runs. True when that is new (the function is
// put on the stack again when a path with fewer assigned symbols reaches it).
ck_visit :: proc(fi: int, c: []u64, visited: []bool, cond: [][]u64, stack: ^[dynamic]int, touched: ^[dynamic]int) -> bool {
	if !visited[fi] {
		visited[fi] = true
		cond[fi] = c
		append(stack, fi)
		append(touched, fi)
		return true
	}
	if len(cond[fi]) == 0 {
		return false
	}
	m := ck_cond_meet(cond[fi], c)
	if ck_cond_same(m, cond[fi]) {
		return false
	}
	cond[fi] = m
	append(stack, fi)
	return true
}

ck_mark_fn_read_maybe_unbound :: proc(fi: int, g: u32) {
	symbols[g].needs_set_flag = true
	for rn in ck_funcs[fi].read_nodes {
		if nodes[rn].kind == .Name && nodes[rn].b == g {
			nodes[rn].flags += {.Maybe_Unbound}
		}
	}
}

ck_check_calls :: proc() {
	// Index escaping functions by how they escape:
	//   * mod_uncond_esc: escaped by module-level code with len(end_must) == 0, sorted by earliest active top_order
	//   * mod_cond_escapees: escaped by module-level code with len(end_must) > 0, sorted by earliest active top_order
	//   * fn_escapees_by[by_fi]: escaped by function `by_fi` (e.by >= 0) with earliest active top_order
	Mod_Escapee :: struct {
		ei:      int,
		min_top: int,
	}
	Fn_Esc_Entry :: struct {
		ei:      int,
		min_top: int,
	}
	n_funcs := len(ck_funcs)
	mod_uncond_esc := make([dynamic]Mod_Escapee, 0, 16, context.temp_allocator)
	mod_cond_escapees := make([dynamic]Mod_Escapee, 0, 16, context.temp_allocator)
	fn_escapees_by := make([][dynamic]Fn_Esc_Entry, n_funcs, context.temp_allocator)
	fn_is_lib := make([]bool, n_funcs, context.temp_allocator)
	fn_is_init := make([]bool, n_funcs, context.temp_allocator)
	fn_calls := make([][]int, n_funcs, context.temp_allocator)
	fn_named := make([][]int, n_funcs, context.temp_allocator)

	for fn, ei in ck_funcs {
		fn_name := intern_get(symbols[fn.sym].name)
		if ck_has_prefix(fn_name, "__canopy_getmod_") || ck_has_prefix(fn_name, "__canopy_init_") {
			fn_is_init[ei] = true
		}
		if ld_pos_is_lib_or_tp(nodes[fn.node].pos) {
			fn_is_lib[ei] = true
		}
		if len(fn.calls) > 0 {
			cs := make([]int, len(fn.calls), context.temp_allocator)
			for callee, ci in fn.calls {
				cs[ci] = ck_func_of[callee]
			}
			fn_calls[ei] = cs
		}
		if len(fn.named) > 0 {
			ns := make([]int, len(fn.named), context.temp_allocator)
			for callee, ni in fn.named {
				ns[ni] = ck_func_of[callee]
			}
			fn_named[ei] = ns
		}
		if fn.method != 0 || !ck_insts[fn.inst].dyn {
			continue
		}
		t := ck_tmpls[ck_insts[fn.inst].tmpl]
		min_uncond_top := max(int)
		min_cond_top := max(int)
		for e in t.esc {
			if e.by < 0 {
				eff := max(t.top_order, e.top_order)
				if len(e.end_must) == 0 {
					if eff < min_uncond_top {
						min_uncond_top = eff
					}
				} else {
					if eff < min_cond_top {
						min_cond_top = eff
					}
				}
			} else if e.by < n_funcs {
				eff := max(t.top_order, e.top_order)
				list := &fn_escapees_by[e.by]
				if len(list^) == 0 || list[len(list^) - 1].ei != ei {
					append(list, Fn_Esc_Entry{ei = ei, min_top = eff})
				} else if eff < list[len(list^) - 1].min_top {
					list[len(list^) - 1].min_top = eff
				}
			}
		}
		if min_uncond_top < max(int) {
			append(&mod_uncond_esc, Mod_Escapee{ei = ei, min_top = min_uncond_top})
		}
		if min_cond_top < max(int) {
			append(&mod_cond_escapees, Mod_Escapee{ei = ei, min_top = min_cond_top})
		}
	}
	cmp_mod_esc :: proc(a, b: Mod_Escapee) -> bool {
		if a.min_top != b.min_top {
			return a.min_top < b.min_top
		}
		return a.ei < b.ei
	}
	slice.sort_by(mod_uncond_esc[:], cmp_mod_esc)
	slice.sort_by(mod_cond_escapees[:], cmp_mod_esc)

	// the sites in execution order: a function that an earlier site ran has run when a later site is reached
	order := make([]int, len(ck_sites), context.temp_allocator)
	for si in 0 ..< len(ck_sites) {
		order[si] = si
	}
	slice.sort_by(order, proc(a, b: int) -> bool {
		oa := ck_sites[a].top_order
		ob := ck_sites[b].top_order
		if oa != ob {
			return oa < ob
		}
		return a < b
	})

	ran := make([]bool, n_funcs, context.temp_allocator)
	in_dyn_closed := make([]bool, n_funcs, context.temp_allocator)
	dyn_closed_readers := make([dynamic]int, 0, 16, context.temp_allocator)
	dyn_stack := make([dynamic]int, 0, 64, context.temp_allocator)
	dyn_pending_named := make([dynamic]int, 0, 32, context.temp_allocator)
	in_dyn_pending_named := make([]bool, n_funcs, context.temp_allocator)
	dyn_pending_esc := make([dynamic]Fn_Esc_Entry, 0, 32, context.temp_allocator)
	dyn_pending_esc_top := make([]int, n_funcs, context.temp_allocator)
	for i in 0 ..< n_funcs {
		dyn_pending_esc_top[i] = max(int)
	}
	mod_uncond_cursor := 0

	visited := make([]bool, n_funcs, context.temp_allocator)
	cond := make([][]u64, n_funcs, context.temp_allocator)
	ck_site_cond = cond
	stack := make([dynamic]int, 0, 64, context.temp_allocator)
	touched := make([dynamic]int, 0, 64, context.temp_allocator)
	popped_for_esc := make([dynamic]int, 0, 64, context.temp_allocator)

	for si in order {
		site := ck_sites[si]
		clear(&stack)
		clear(&touched)
		clear(&popped_for_esc)
		root := -1
		root_name := "a call through a function value"
		dyn_seen := false
		base_esc_checked := false
		dyn_readers_checked := 0
		if site.callee != 0 {
			root = ck_func_of[site.callee]
			ck_visit(root, nil, visited, cond, &stack, &touched)
			root_name = intern_get(symbols[site.callee].name)
		} else {
			dyn_seen = true
		}
		for {
			for len(stack) > 0 {
				fi := pop(&stack)
				if dyn_seen && fi != root && in_dyn_closed[fi] {
					continue
				}
				if len(fn_escapees_by[fi]) > 0 {
					append(&popped_for_esc, fi)
				}
				fn := ck_funcs[fi]
				if fn.top_order > site.top_order {
					if fn_is_init[fi] {
						continue
					}
					if fi == root {
						fatal(site.pos, "function '%s' is called before its definition has executed (a module-level call runs the body at that point)", root_name)
					}
					if fn_is_lib[fi] {
						continue
					}
					fn_name := intern_get(symbols[fn.sym].name)
					fatal(site.pos, "call to '%s' runs '%s' (reachable through calls), which is defined later in the file than this call", root_name, fn_name)
				}
				if !fn_is_init[fi] && (fi == root || !fn_is_lib[fi]) {
					for g in fn.reads {
						if !ck_bits_has(site.assigned, g) && !ck_bits_has(cond[fi], g) && !cdef_own_binding(fn.sym, g) && !rtc_hidden_cls_var(g) {
							if fn_is_lib[fi] && symbols[g].needs_set_flag {
								if symbols[g].kind == .Global {
									ck_mark_fn_read_maybe_unbound(fi, g)
								}
								continue
							}
							if symbols[g].kind == .Global && ck_bits_has(site.may, g) {
								ck_mark_fn_read_maybe_unbound(fi, g)
								continue
							}
							var_name := intern_get(symbols[g].name)
							if fi == root {
								fatal(site.pos, "call to '%s' reads the module variable '%s', which is not definitely assigned at this point", root_name, var_name)
							}
							fn_name := intern_get(symbols[fn.sym].name)
							if root < 0 {
								fatal(site.pos, "a call through a function value may run '%s', which reads the module variable '%s', but '%s' is not definitely assigned at this point", fn_name, var_name, var_name)
							}
							fatal(site.pos, "call to '%s' runs '%s', which reads the module variable '%s', but '%s' is not definitely assigned at this point", root_name, fn_name, var_name, var_name)
						}
					}
				}
				for callee_fi in fn_calls[fi] {
					if dyn_seen && in_dyn_closed[callee_fi] {
						continue
					}
					ck_visit(callee_fi, cond[fi], visited, cond, &stack, &touched)
				}
				for callee_fi in fn_named[fi] {
					// a method of a class whose statement has not run at this site cannot be reached by name
					if ck_funcs[callee_fi].top_order > site.top_order {
						continue
					}
					if dyn_seen && in_dyn_closed[callee_fi] {
						continue
					}
					ck_visit(callee_fi, cond[fi], visited, cond, &stack, &touched)
				}
				if fn.dyn_calls {
					dyn_seen = true
				}
			}
			// a function made a value by code that this call runs can be called by a dynamic call it runs, whatever the order
			progressed := false
			if dyn_seen {
				if !base_esc_checked {
					base_esc_checked = true
					// Advance the monotone unconditional dynamic closure to site.top_order + current ran.
					for mod_uncond_cursor < len(mod_uncond_esc) && mod_uncond_esc[mod_uncond_cursor].min_top <= site.top_order {
						ei := mod_uncond_esc[mod_uncond_cursor].ei
						mod_uncond_cursor += 1
						if !in_dyn_closed[ei] {
							append(&dyn_stack, ei)
						}
					}
					if len(dyn_pending_esc) > 0 {
						kept := 0
						for entry in dyn_pending_esc {
							if entry.min_top <= site.top_order {
								if !in_dyn_closed[entry.ei] {
									append(&dyn_stack, entry.ei)
								}
							} else if !in_dyn_closed[entry.ei] {
								dyn_pending_esc[kept] = entry
								kept += 1
							}
						}
						resize(&dyn_pending_esc, kept)
					}
					if len(dyn_pending_named) > 0 {
						kept := 0
						for cfi in dyn_pending_named {
							if ck_funcs[cfi].top_order <= site.top_order {
								in_dyn_pending_named[cfi] = false
								if !in_dyn_closed[cfi] {
									append(&dyn_stack, cfi)
								}
							} else if !in_dyn_closed[cfi] {
								dyn_pending_named[kept] = cfi
								kept += 1
							}
						}
						resize(&dyn_pending_named, kept)
					}
					for len(dyn_stack) > 0 {
						fi := pop(&dyn_stack)
						if in_dyn_closed[fi] {
							continue
						}
						fn := ck_funcs[fi]
						if fn.top_order > site.top_order {
							if !fn_is_init[fi] && !fn_is_lib[fi] {
								if fi == root {
									fatal(site.pos, "function '%s' is called before its definition has executed (a module-level call runs the body at that point)", root_name)
								}
								fn_name := intern_get(symbols[fn.sym].name)
								fatal(site.pos, "call to '%s' runs '%s' (reachable through calls), which is defined later in the file than this call", root_name, fn_name)
							}
							// init/lib function defined later: ran[fi] still becomes true, and its body
							// will enter in_dyn_closed once site.top_order reaches fn.top_order.
							if !ran[fi] {
								ran[fi] = true
								for entry in fn_escapees_by[fi] {
									if !in_dyn_closed[entry.ei] && entry.min_top < dyn_pending_esc_top[entry.ei] {
										dyn_pending_esc_top[entry.ei] = entry.min_top
										if entry.min_top <= site.top_order {
											append(&dyn_stack, entry.ei)
										} else {
											append(&dyn_pending_esc, entry)
										}
									}
								}
							}
							if !in_dyn_pending_named[fi] {
								in_dyn_pending_named[fi] = true
								append(&dyn_pending_named, fi)
							}
							continue
						}
						in_dyn_closed[fi] = true
						ran[fi] = true
						if !fn_is_init[fi] && !fn_is_lib[fi] && len(fn.reads) > 0 {
							append(&dyn_closed_readers, fi)
						}
						for callee_fi in fn_calls[fi] {
							if !in_dyn_closed[callee_fi] {
								append(&dyn_stack, callee_fi)
							}
						}
						for callee_fi in fn_named[fi] {
							if in_dyn_closed[callee_fi] {
								continue
							}
							if ck_funcs[callee_fi].top_order > site.top_order {
								if !in_dyn_pending_named[callee_fi] {
									in_dyn_pending_named[callee_fi] = true
									append(&dyn_pending_named, callee_fi)
								}
							} else {
								append(&dyn_stack, callee_fi)
							}
						}
						for entry in fn_escapees_by[fi] {
							if in_dyn_closed[entry.ei] {
								continue
							}
							if entry.min_top <= site.top_order {
								append(&dyn_stack, entry.ei)
							} else if entry.min_top < dyn_pending_esc_top[entry.ei] {
								dyn_pending_esc_top[entry.ei] = entry.min_top
								append(&dyn_pending_esc, entry)
							}
						}
					}
					// Check module-variable reads for the non-lib functions in in_dyn_closed.
					for ri in dyn_readers_checked ..< len(dyn_closed_readers) {
						fi := dyn_closed_readers[ri]
						if fi == root {
							continue
						}
						fn := ck_funcs[fi]
						for g in fn.reads {
							if !ck_bits_has(site.assigned, g) && !cdef_own_binding(fn.sym, g) && !rtc_hidden_cls_var(g) {
								if symbols[g].kind == .Global && ck_bits_has(site.may, g) {
									ck_mark_fn_read_maybe_unbound(fi, g)
									continue
								}
								var_name := intern_get(symbols[g].name)
								fn_name := intern_get(symbols[fn.sym].name)
								if root < 0 {
									fatal(site.pos, "a call through a function value may run '%s', which reads the module variable '%s', but '%s' is not definitely assigned at this point", fn_name, var_name, var_name)
								}
								fatal(site.pos, "call to '%s' runs '%s', which reads the module variable '%s', but '%s' is not definitely assigned at this point", root_name, fn_name, var_name, var_name)
							}
						}
					}
					dyn_readers_checked = len(dyn_closed_readers)

					for me in mod_cond_escapees {
						if me.min_top > site.top_order {
							break
						}
						if in_dyn_closed[me.ei] || (visited[me.ei] && len(cond[me.ei]) == 0) {
							continue
						}
						if esc, c := ck_escaped_by(me.ei, site.top_order, ran, visited); esc {
							if ck_visit(me.ei, c, visited, cond, &stack, &touched) {
								progressed = true
							}
						}
					}
				}
				if len(popped_for_esc) > 0 {
					for by_fi in popped_for_esc {
						for entry in fn_escapees_by[by_fi] {
							ei := entry.ei
							if in_dyn_closed[ei] || (visited[ei] && len(cond[ei]) == 0) {
								continue
							}
							if esc, c := ck_escaped_by(ei, site.top_order, ran, visited); esc {
								if ck_visit(ei, c, visited, cond, &stack, &touched) {
									progressed = true
								}
							}
						}
					}
					clear(&popped_for_esc)
				}
			}
			if !progressed {
				break
			}
		}
		for fi in touched {
			if !ran[fi] {
				ran[fi] = true
				for entry in fn_escapees_by[fi] {
					if !in_dyn_closed[entry.ei] && entry.min_top < dyn_pending_esc_top[entry.ei] {
						dyn_pending_esc_top[entry.ei] = entry.min_top
						append(&dyn_pending_esc, entry)
					}
				}
			}
			visited[fi] = false
			cond[fi] = nil
		}
	}
	if !ck_eval_globals {
		for fi in ck_eval_func_indices {
			if fi >= 0 && fi < len(ran) && ran[fi] {
				ck_eval_globals = true
				ck_changed = true
				break
			}
		}
	}
}

// ---------------------------------------------------------------------------
// Names
// ---------------------------------------------------------------------------

ck_object_sym: u32 // the Builtin symbol of the name `object` (0: not made yet)
ck_eval_sym: u32 // the Builtin symbol of `eval` (lazy so user `def eval` / `eval = ...` shadows cleanly)
ck_exec_sym: u32
ck_compile_sym: u32
ck_import_sym: u32
ck_input_sym: u32

ck_object_symbol :: proc(name: u32) -> u32 {
	if ck_object_sym == 0 {
		ck_object_sym = sym_add(Symbol{name = name, kind = .Builtin, builtin = .Object_Cls})
	}
	return ck_object_sym
}

ck_eval_symbol :: proc(name: u32, allow_import: bool = false) -> (u32, bool) {
	switch name {
	case u32(Name_Id.Eval):
		if ck_eval_sym == 0 {
			ck_eval_sym = sym_add(Symbol{name = name, kind = .Builtin, builtin = .Eval})
		}
		return ck_eval_sym, true
	case u32(Name_Id.Exec):
		if ck_exec_sym == 0 {
			ck_exec_sym = sym_add(Symbol{name = name, kind = .Builtin, builtin = .Exec})
		}
		return ck_exec_sym, true
	case u32(Name_Id.Compile):
		if ck_compile_sym == 0 {
			ck_compile_sym = sym_add(Symbol{name = name, kind = .Builtin, builtin = .Compile})
		}
		return ck_compile_sym, true
	case u32(Name_Id.Dunder_Import):
		if !allow_import {
			return 0, false
		}
		if ck_import_sym == 0 {
			ck_import_sym = sym_add(Symbol{name = name, kind = .Builtin, builtin = .Dunder_Import})
		}
		return ck_import_sym, true
	}
	if allow_import && intern_get(name) == "input" {
		if ck_input_sym == 0 {
			ck_input_sym = sym_add(Symbol{name = name, kind = .Builtin, builtin = .Misc_Fn})
		}
		return ck_input_sym, true
	}
	return 0, false
}

ck_cbody_ns_sym: u32
ck_dir_funcs: map[u32]bool // Func_Def nodes calling 0-arg dir(): all locals need needs_set_flag
ck_dir_mods:  map[int]bool // module indices whose module-level code calls 0-arg dir(): all globals need needs_set_flag

ck_has_prefix :: proc(s, p: string) -> bool {
	return len(s) >= len(p) && s[:len(p)] == p
}

// Non-main modules have their own globals mangled (__canopy_m<tag>_...). Never let an unmangled
// __main__ (unit 0) global, function, or class leak into a non-main module's namespace.
ck_is_leaked_main_global :: proc(pos: u32, gsym: u32) -> bool {
	if pos == 0 || !source_is_combined || unit_of_pos(pos) == 0 {
		return false
	}
	gs := symbols[gsym]
	if gs.kind != .Global && gs.kind != .Func && gs.kind != .Class {
		return false
	}
	if gs.node == 0 || int(gs.node) >= len(nodes) || unit_of_pos(nodes[gs.node].pos) != 0 {
		return false
	}
	nm := intern_get(gs.name)
	return !ck_has_prefix(nm, "__canopy_") && !ck_has_prefix(nm, "__comp_") &&
		!ck_has_prefix(nm, "__genexpr_") && !ck_has_prefix(nm, "__ge_")
}

ck_lookup_opt :: proc(name: u32, allow_import: bool = false, pos: u32 = 0) -> (u32, bool) {
	for i := len(ck_comp_vars) - 1; i >= 0; i -= 1 {
		if ck_comp_vars[i][0] == name {
			return ck_comp_vars[i][1], true
		}
	}
	if ck_cur_func != 0 {
		if sym, found := ck_local_get(name); found {
			return sym, true
		}
	}
	if sym, found := ck_glob_get(name); found && !ck_is_leaked_main_global(pos, sym) {
		return sym, true
	}
	if intern_get(name) == "object" {
		return ck_object_symbol(name), true
	}
	if sym, ok := ck_eval_symbol(name, allow_import); ok {
		return sym, true
	}
	return 0, false
}

ck_lookup :: proc(name: u32, pos: u32) -> u32 {
	for i := len(ck_comp_vars) - 1; i >= 0; i -= 1 {
		if ck_comp_vars[i][0] == name {
			return ck_comp_vars[i][1]
		}
	}
	if ck_cur_func != 0 {
		if sym, found := ck_local_get(name); found {
			return sym
		}
	}
	if ck_sys_imported && name == ck_nm.sys {
		fatal(pos, "'sys' can only be used as sys.<name> or as a module value: it cannot be assigned, called or deleted")
	}
	if len(ck_mod_aliases) > 0 && name in ck_mod_aliases {
		fatal(pos, "'%s' is an imported module: use it as %s.<name>, it is not a value", intern_get(name), intern_get(name))
	}
	if ck_cur_func == 0 && len(ck_from_pos) > 0 {
		if imp_pos, found := ck_from_pos[name]; found && pos < imp_pos {
			fatal(pos, "'%s' is used before its import", intern_get(name))
		}
	}
	if sym, found := ck_glob_get(name); found && !ck_is_leaked_main_global(pos, sym) {
		return sym
	}
	text := intern_get(name)
	if text == "object" {
		return ck_object_symbol(name)
	}
	if sym, ok := ck_eval_symbol(name, ld_pos_is_lib_or_tp(pos)); ok {
		return sym
	}
	for known in CK_PY_BUILTINS {
		if known == text {
			fatal(pos, "the builtin '%s' is not supported yet", text)
		}
	}
	if len(text) > 4 && text[:2] == "__" && text[len(text) - 2:] == "__" {
		fatal(pos, "'%s' is not supported: only __name__ is available", text)
	}
	fatal(pos, "undefined name '%s': name '%s' is not defined here", text, text)
}

ck_note_read :: proc(sym: u32) {
	reads := &ck_funcs[ck_cur_fi].reads
	for r in reads^ {
		if r == sym {
			return
		}
	}
	append(reads, sym)
}

// A read of a variable of the scope being checked (local, parameter, or module variable at module level).
ck_check_assigned :: proc(n: u32, sym: u32) {
	nd := nodes[n]
	nodes[n].flags -= {.Maybe_Unbound}
	if ck_flow.dead || ck_bits_has(ck_flow.must[:], sym) {
		if symbols[sym].type == TY_INVALID && ck_strict {
			if ld_pos_is_lib_or_tp(nd.pos) {
				ck_widen(sym, TY_VALUE)
				return
			}
			fatal(nd.pos, "variable '%s' is read before its first assignment, so its type is not known yet", intern_get(nd.a))
		}
		return
	}
	if ck_bits_has(ck_flow.may[:], sym) {
		if symbols[sym].type == TY_INVALID && ck_strict {
			if ld_pos_is_lib_or_tp(nd.pos) {
				ck_widen(sym, TY_VALUE)
				nodes[n].flags += {.Maybe_Unbound}
				return
			}
			fatal(nd.pos, "variable '%s' is read before its first assignment, so its type is not known yet", intern_get(nd.a))
		}
		nodes[n].flags += {.Maybe_Unbound}
		symbols[sym].needs_set_flag = true
		return
	}
	if ck_cur_func != 0 {
		if gsym, is_global := ck_glob_get(nd.a); is_global && symbols[gsym].kind == .Global {
			fatal(nd.pos, "variable '%s' referenced before assignment (it is assigned in this function, so it is local here; 'global' is not supported)", intern_get(nd.a))
		}
	}
	if ld_pos_is_lib_or_tp(nd.pos) {
		if symbols[sym].type == TY_INVALID {
			ck_widen(sym, TY_VALUE)
		}
		nodes[n].flags += {.Maybe_Unbound}
		symbols[sym].needs_set_flag = true
		return
	}
	fatal(nd.pos, "variable '%s' referenced before assignment: no assignment can reach this read", intern_get(nd.a))
}

// A name used as a value.
ck_name_read :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	if alias, is_alias := ck_module_alias_of(n); is_alias && alias.kind == .Native {
		ck_check_alias_use(n)
		if intern_get(alias.native) == "builtins" {
			ck_eval_used = true
			ck_mark_eval_globals()
		}
		nodes[n].b = 0
		nodes[n].c = alias.native
		nodes[n].d = ATTR_NATIVE
		return TY_VALUE
	}
	if alias, is_alias := ck_module_alias_of(n); is_alias && alias.kind == .Math && ld_pos_is_lib_or_tp(nd.pos) {
		ck_check_alias_use(n)
		nodes[n].b = 0
		nodes[n].c = intern("math")
		nodes[n].d = ATTR_NATIVE
		return TY_VALUE
	}
	if ck_is_sys_name(n) {
		if ck_sys_used_early(nd.pos) {
			fatal(nd.pos, "'sys' is used before 'import sys': put the import above this use")
		}
		nodes[n].b = 0
		nodes[n].c = ck_nm.sys
		nodes[n].d = ATTR_NATIVE
		return TY_VALUE
	}
	in_cbody := ck_cbody_ns_sym != 0 && len(ck_comp_vars) == 0
	if in_cbody {
		text := intern_get(nd.a)
		if !ck_has_prefix(text, "__canopy_") && nd.a != u32(Name_Id.Dunder_Name) && !(nd.a in ld_display_names) {
			if _, found := ck_lookup_opt(nd.a, ld_pos_is_lib_or_tp(nd.pos), nd.pos); !found {
				ns_name := symbols[ck_cbody_ns_sym].name
				ns_ref := node_add(Node{kind = .Name, pos = nd.pos, a = ns_name, b = ck_cbody_ns_sym, type = symbols[ck_cbody_ns_sym].type})
				key_lit := node_add(Node{kind = .Str_Lit, pos = nd.pos, a = nd.a, type = TY_STR})
				callee_sym, _ := ck_glob_get(intern("__canopy_ns_req"))
				callee_ref := node_add(Node{kind = .Name, pos = nd.pos, a = intern("__canopy_ns_req"), b = callee_sym})
				nodes[n] = Node{kind = .Call, pos = nd.pos, a = callee_ref, b = list_add([]u32{ns_ref, key_lit}), builtin = .Cls_Ns_Req, type = TY_VALUE}
				return TY_VALUE
			}
		}
	}
	// Fast path: check comprehension vars and function locals before any global/lib checks.
	sym: u32
	resolved := false
	for i := len(ck_comp_vars) - 1; i >= 0; i -= 1 {
		if ck_comp_vars[i][0] == nd.a {
			sym = ck_comp_vars[i][1]
			resolved = true
			break
		}
	}
	if !resolved && ck_cur_func != 0 {
		if lsym, found := ck_local_get(nd.a); found {
			sym = lsym
			resolved = true
		}
	}
	if !resolved {
		is_mod_alias := len(ck_mod_aliases) > 0 && nd.a in ck_mod_aliases
		if !(ck_sys_imported && nd.a == ck_nm.sys) && !is_mod_alias {
			if gsym, found := ck_glob_get(nd.a); found && !ck_is_leaked_main_global(nd.pos, gsym) {
				if ck_cur_func == 0 && len(ck_from_pos) > 0 {
					if imp_pos, has_imp := ck_from_pos[nd.a]; has_imp && nd.pos < imp_pos {
						fatal(nd.pos, "'%s' is used before its import", intern_get(nd.a))
					}
				}
				sym = gsym
				resolved = true
			}
		}
	}
	if !resolved {
		if ld_pos_is_lib_or_tp(nd.pos) && !(ck_sys_imported && nd.a == ck_nm.sys) {
			if !(len(ck_mod_aliases) > 0 && nd.a in ck_mod_aliases) {
				if lsym, found := ck_lookup_opt(nd.a, true, nd.pos); found {
					sym = lsym
					resolved = true
				} else {
					if mod_name := ld_pos_mod_name(nd.pos); mod_name != "" {
						nodes[n].b = 0
						nodes[n].c = intern(mod_name)
						nodes[n].d = ATTR_MOD_GLOBAL
						return TY_VALUE
					}
					text := intern_get(nd.a)
					nodes[n].flags += {.Rt_Error}
					ck_rt_errors[n] = Ck_Rt_Error{kind = "NameError", message = fmt.aprintf("name '%s' is not defined", text)}
					return TY_VALUE
				}
			}
		}
		if !resolved {
			sym = ck_lookup(nd.a, nd.pos)
		}
	}
	s := symbols[sym]
	nodes[n].flags -= {.Maybe_Unbound, .Cls_Ns_Lookup}
	want_ns_try := in_cbody && sym != ck_cbody_ns_sym && !ck_has_prefix(intern_get(nd.a), "__canopy_") && nd.a != u32(Name_Id.Dunder_Name) && !(nd.a in ld_display_names)
	switch s.kind {
	case .Invalid:
		fatal(nd.pos, "internal error: invalid symbol")
	case .Builtin:
		if ck_type_class_name(nd.a) != "" {
			nodes[n].b = sym
			if want_ns_try {
				nodes[n].flags += {.Cls_Ns_Lookup}
			}
			return TY_VALUE
		}
		if s.builtin == .Exc_Class {
			nodes[n].b = sym
			if want_ns_try {
				nodes[n].flags += {.Cls_Ns_Lookup}
			}
			return TY_VALUE
		}
		if s.builtin == .Dunder_Debug {
			nodes[n] = Node{kind = .Bool_Lit, pos = nd.pos, a = 1, type = TY_BOOL}
			return TY_BOOL
		}
		if s.builtin == .Not_Implemented || s.builtin == .Ellipsis || s.builtin == .Open || s.builtin == .Cls_Prepare ||
		   s.builtin == .Eval || s.builtin == .Exec || s.builtin == .Compile || s.builtin == .Dunder_Import || s.builtin == .Zip || s.builtin == .Min || s.builtin == .Max ||
		   (s.builtin == .Misc_Fn && ld_pos_is_lib_or_tp(nd.pos)) {
			if s.builtin == .Eval || s.builtin == .Exec {
				ck_eval_used = true
				ck_mark_eval_globals()
			}
			nodes[n].b = sym
			if want_ns_try && s.builtin != .Cls_Prepare {
				nodes[n].flags += {.Cls_Ns_Lookup}
			}
			return TY_VALUE
		}
		if s.builtin == .Math_Const {
			nodes[n].b = sym
			if want_ns_try {
				nodes[n].flags += {.Cls_Ns_Lookup}
				return TY_VALUE
			}
			return TY_FLOAT
		}
		if s.builtin == .Math_Fn {
			if ld_pos_is_lib_or_tp(nd.pos) && ck_math_value_lambda(n, Math_Fn(s.node)) {
				return ck_lambda(n)
			}
			fatal(nd.pos, "module function '%s' cannot be used as a value: call it directly", intern_get(nd.a))
		}
		if ld_pos_is_lib_or_tp(nd.pos) && ck_builtin_value_lambda(n) {
			return ck_lambda(n)
		}
		if s.builtin != .None {
			fatal(nd.pos, "the builtin function '%s' cannot be used as a value: functions are not first-class, they can only be called", intern_get(nd.a))
		}
	case .Func:
		// A function used as a value (item 5): it escapes, and the value is that of its dynamic instance.
		inst := ck_tmpl_dyn_inst(ck_sym_tmpl[sym])
		ck_esc_add(ck_sym_tmpl[sym])
		nodes[n].b = ck_insts[inst].sym
		if want_ns_try {
			nodes[n].flags += {.Cls_Ns_Lookup}
		}
		return TY_VALUE
	case .Global:
		if ck_cur_func != 0 {
			ck_note_read(sym)
			append(&ck_funcs[ck_cur_fi].read_nodes, n)
			if ck_has_prefix(intern_get(nodes[ck_cur_func].a), "__canopy_getmod_") || (ld_pos_is_lib_or_tp(nd.pos) && (symbols[sym].needs_set_flag || !ck_mod_bits_has(ck_mod_end_must[:], sym))) {
				nodes[n].flags += {.Maybe_Unbound}
				symbols[sym].needs_set_flag = true
			}
		} else {
			ck_check_assigned(n, sym)
		}
	case .Local, .Param:
		ck_check_assigned(n, sym)
	case .Comp_Var:
		// always bound where it is visible
	case .Class, .Method:
		if s.kind == .Class {
			ck_class_ref(n, sym)
			if want_ns_try {
				nodes[n].flags += {.Cls_Ns_Lookup}
			}
			return TY_VALUE
		}
		fatal(nd.pos, "the class '%s' cannot be used as a value: a class can only be called to make an instance or be the object of an attribute", intern_get(nd.a))
	}
	nodes[n].b = sym
	if want_ns_try {
		nodes[n].flags += {.Cls_Ns_Lookup}
		return TY_VALUE
	}
	return symbols[sym].type
}

// Resolve the Name node of an assignment target to its symbol (a global is created at its first
// assignment at module level).
ck_target :: proc(target: u32) -> u32 {
	nd := nodes[target]
	if nd.kind != .Name {
		fatal(nd.pos, "assignment target must be a plain name")
	}
	ck_check_reserved(nd.a, nd.pos, "assign to")
	sym: u32
	if ck_cur_func != 0 && .Global_Target in nd.flags {
		existing, found := ck_glob_get(nd.a)
		if !found || symbols[existing].kind != .Global {
			fatal(nd.pos, "'global %s': the module has no variable '%s' (a variable that a function declares global must also be assigned at module level)", intern_get(nd.a), intern_get(nd.a))
		}
		sym = existing
	} else if ck_cur_func != 0 {
		found: bool
		sym, found = ck_local_get(nd.a)
		if !found {
			fatal(nd.pos, "internal error: local '%s' was not collected", intern_get(nd.a))
		}
	} else {
		existing, found := ck_glob_get(nd.a)
		if found {
			if symbols[existing].kind == .Func {
				fatal(nd.pos, "cannot assign to '%s': it is already defined as a function", intern_get(nd.a))
			}
			if symbols[existing].kind == .Class {
				fatal(nd.pos, "cannot assign to '%s': it is already defined as a class", intern_get(nd.a))
			}
			if symbols[existing].kind == .Builtin {
				sym = sym_add(Symbol{name = nd.a, kind = .Global, node = target, type = ck_var_types[ck_key(0, nd.a)]})
				ck_glob_set(nd.a, sym)
			} else {
				sym = existing
			}
		} else {
			sym = sym_add(Symbol{name = nd.a, kind = .Global, node = target, type = ck_var_types[ck_key(0, nd.a)]})
			ck_glob_set(nd.a, sym)
		}
	}
	nodes[target].b = sym
	return sym
}

// Assign a value of type `vt` to the target name. A declared variable keeps its type (the value must fit); an
// unannotated one takes the join of all its values.
ck_assign :: proc(target: u32, vt: Type_Id, assigned: bool) {
	sym := ck_target(target)
	vtype := TY_VALUE if vt == TY_VIEW && ld_pos_is_lib_or_tp(nodes[target].pos) else vt
	if ck_declared[sym] {
		if vtype == TY_VIEW {
			ck_unsupported(nodes[target].pos, "a dict view can only be assigned to an unannotated variable that holds nothing but dict views (a view that ends up in a declared or mixed-type variable would reach the set operators of a Value, which canopy does not have)")
		}
		ck_store_check(sym, vtype, nodes[target].pos)
	} else {
		ck_widen(sym, vtype)
		if vtype == TY_VIEW && symbols[sym].type != TY_VIEW {
			ck_unsupported(nodes[target].pos, "a dict view can only be assigned to an unannotated variable that holds nothing but dict views (a view that ends up in a declared or mixed-type variable would reach the set operators of a Value, which canopy does not have)")
		}
	}
	ck_bound[sym] = true
	nodes[target].type = symbols[sym].type
	if assigned {
		ck_flow_set(&ck_flow, sym)
	}
}

// An assignment target of an Assign statement: a name or a subscript.
ck_assign_target :: proc(target: u32, vt: Type_Id) {
	#partial switch nodes[target].kind {
	case .Name:
		ck_assign(target, vt, true)
	case .Subscript:
		nodes[target].type = ck_subscript(target, .Store)
		ck_attach_pending(ck_cur_stmt)
	case .Attribute:
		nodes[target].type = ck_attr_access(target, .Store)
	case:
		fatal(nodes[target].pos, "assignment target must be a name or a subscript")
	}
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

// The statement lists of a Try: the body, the body of each handler, the else list and the finally list (0 when absent).
ck_try_blocks :: proc(nd: Node) -> [dynamic]u32 {
	out := make([dynamic]u32, 0, 8, context.temp_allocator)
	append(&out, nd.a)
	for h in list_get(nd.b) {
		append(&out, nodes[h].c)
	}
	append(&out, nd.c, nd.d)
	return out
}

// dst |= src
ck_bits_or :: proc(dst: ^[dynamic]u64, src: [dynamic]u64) {
	for word, i in src {
		for len(dst) <= i {
			append(dst, 0)
		}
		dst[i] |= word
	}
}

ck_block :: proc(ref: u32) {
	ck_depth += 1
	for stmt in list_get(ref) {
		ck_stmt(stmt)
	}
	ck_depth -= 1
}

ck_cond :: proc(n: u32) {
	ck_expr(n, true)
}

// After a loop: the paths that leave it are the loop-head state (the condition false / the range
// exhausted), the end of the body, the `continue`s and the `break`s.
ck_loop_exit :: proc(head: Ck_Flow, loop: Ck_Loop) -> Ck_Flow {
	result := ck_flow_merge(head, loop.exit)
	result = ck_flow_merge(result, ck_flow)
	return ck_flow_merge(result, loop.cont)
}

ck_stmt :: proc(s: u32) {
	nd := nodes[s]
	ck_cur_stmt = s
	defer if nd.kind != .If && nd.kind != .While && nd.kind != .For && nd.kind != .Try {
		ck_attach_pending(s)
	}
	#partial switch nd.kind {
	case .Expr_Stmt:
		ck_expr_view(nd.a, true)
	case .Assign:
		ck_check_dunder_targets(nd)
		names_only := nodes[nd.a].kind == .Name
		for extra_target in list_get(nd.c) {
			if nodes[extra_target].kind != .Name {
				names_only = false
			}
		}
		vt := ck_expr_view(nd.b, names_only)
		ck_assign_target(nd.a, vt)
		for extra_target in list_get(nd.c) {
			ck_assign_target(extra_target, vt)
		}
	case .Ann_Assign:
		declared := ck_annotation(nd.b)
		value_type := TY_INVALID
		if nd.c != 0 {
			value_type = ck_expr(nd.c, false)
		}
		sym := ck_target(nd.a)
		if ck_cur_func == 0 && ck_slot_names[nodes[nd.a].a] {
			fatal(nd.pos, "cannot annotate '%s': it is also defined as a function, so its type cannot be declared", intern_get(nodes[nd.a].a))
		}
		if ck_bound[sym] || ck_declared[sym] {
			if ld_pos_is_lib_or_tp(nd.pos) {
				if nd.c != 0 {
					ck_store_check(sym, value_type, nodes[nd.a].pos)
					nodes[nd.a].type = symbols[sym].type
					ck_flow_set(&ck_flow, sym)
					ck_bound[sym] = true
				} else {
					nodes[nd.a].type = symbols[sym].type
				}
				return
			}
			fatal(nd.pos, "variable '%s' already has a type: annotate a variable only once, at its first assignment", intern_get(nodes[nd.a].a))
		}
		key := ck_key(ck_cur_func, nodes[nd.a].a)
		slot_type := ck_slot_type(declared, key)
		forced := ck_value_vars[key]
		if forced {
			slot_type = TY_VALUE
		}
		if allowed := ck_allowed(declared); allowed != 0 && !forced {
			ck_slot_of[sym] = Ck_Slot{key = key, allowed = allowed}
		}
		symbols[sym].type = slot_type
		ck_declared[sym] = true
		nodes[nd.a].type = slot_type
		if nd.c != 0 {
			// the hidden global of a parameter default that holds a Value (`def f(a: int = ...)`): the annotation is a hint, so the
			// global is a Value too (the warnings pass skips hidden names and cannot plan this widening)
			if value_type == TY_VALUE && name_is_hidden_default(nodes[nd.a].a) {
				ck_force_value_sym(sym)
			}
			ck_store_check(sym, value_type, nodes[nd.a].pos)
			nodes[nd.a].type = symbols[sym].type
			ck_flow_set(&ck_flow, sym)
			ck_bound[sym] = true
		}
	case .Aug_Assign:
		target := nodes[nd.a]
		#partial switch target.kind {
		case .Name:
			ck_check_reserved(target.a, target.pos, "assign to")
			tt := ck_name_read(nd.a)
			nodes[nd.a].type = tt
			vt := ck_expr(nd.b, false)
			res := ck_aug_binary_type(nd.op, tt, vt, nd.a, nd.b, nd.pos)
			sym := nodes[nd.a].b
			if ck_declared[sym] {
				if symbols[sym].type == TY_VALUE || (res == TY_VALUE && w_plan_var_width[target.pos]) {
					ck_force_value_sym(sym)
					nodes[nd.a].type = symbols[sym].type
				} else {
					slot := ck_slot_of[sym]
					stored, grow := ck_slot_store(tt, res, slot.allowed)
					if !stored {
						ck_force_value_sym(sym)
						nodes[nd.a].type = symbols[sym].type
					} else if grow != 0 {
						ck_grow_sym(sym, grow)
						nodes[nd.a].type = symbols[sym].type
					}
				}
			} else {
				ck_widen(sym, res)
				nodes[nd.a].type = symbols[sym].type
			}
			ck_bound[sym] = true
			nodes[s].type = res
		case .Subscript:
			tt := ck_subscript(nd.a, .Aug)
			ck_attach_pending(s)
			nodes[nd.a].type = tt
			vt := ck_expr(nd.b, false)
			nodes[s].type = ck_aug_binary_type(nd.op, tt, vt, nd.a, nd.b, nd.pos)
		case .Attribute:
			tt := ck_attr_access(nd.a, .Load)
			ck_attr_access(nd.a, .Store)
			nodes[nd.a].type = tt
			vt := ck_expr(nd.b, false)
			nodes[s].type = ck_aug_binary_type(nd.op, tt, vt, nd.a, nd.b, nd.pos)
		case:
			fatal(target.pos, "augmented assignment target must be a name, a subscript or an attribute")
		}
	case .If:
		ck_cond(nd.a)
		skip_then, skip_else := false, false
		if ck_spec {
			// P2: in a specialised copy the branch that `isinstance` rules out is neither checked nor emitted.
			if orig, saved := ck_if_orig[s]; saved {
				nodes[s].b = orig[0]
				nodes[s].c = orig[1]
				nd = nodes[s]
			}
			if known, value := ck_const_cond(nd.a); known {
				ck_if_orig[s] = [2]u32{nd.b, nd.c}
				if value {
					skip_else = true
				} else {
					skip_then = true
				}
			}
		}
		esc_mark := len(ck_esc_log)
		entry := ck_flow_clone(ck_flow)
		if skip_then {
			nodes[s].b = 0
			ck_flow.dead = true
		} else {
			ck_block(nd.b)
		}
		ck_esc_close(esc_mark, ck_flow)
		after_then := ck_flow
		else_mark := len(ck_esc_log)
		ck_flow = entry
		if skip_else {
			nodes[s].c = 0
			ck_flow.dead = true
		} else if nd.c != 0 {
			ck_block(nd.c)
		}
		ck_esc_close(else_mark, ck_flow)
		ck_flow = ck_flow_merge(after_then, ck_flow)
	case .While:
		ck_loop_prescan(nd.b)
		ck_cond(nd.a)
		forever := nodes[nd.a].kind == .Bool_Lit && nodes[nd.a].a == 1
		head := ck_flow_clone(ck_flow)
		append(&ck_loops, Ck_Loop{exit = ck_flow_new(true), cont = ck_flow_new(true)})
		ck_block(nd.b)
		loop := pop(&ck_loops)
		if forever {
			ck_flow = loop.exit
		} else {
			ck_flow = ck_loop_exit(head, loop)
		}
	case .For:
		ck_loop_prescan(nd.c)
		ck_may_name(nd.a)
		elem := ck_iterable(nd.b, false, "for loop")
		ck_attach_pending(s)
		head := ck_flow_clone(ck_flow)
		ck_assign(nd.a, elem, true)
		append(&ck_loops, Ck_Loop{exit = ck_flow_new(true), cont = ck_flow_new(true)})
		pushed := false
		if ck_is_range_call(nd.b) {
			pushed = ck_push_nonneg(nd)
		}
		ck_block(nd.c)
		if pushed {
			pop(&ck_nonneg)
		}
		loop := pop(&ck_loops)
		ck_flow = ck_loop_exit(head, loop)
	case .Break:
		if len(ck_loops) == 0 {
			fatal(nd.pos, "'break' outside loop")
		}
		top := &ck_loops[len(ck_loops) - 1]
		top.exit = ck_flow_merge(top.exit, ck_flow)
		ck_flow.dead = true
	case .Continue:
		if len(ck_loops) == 0 {
			fatal(nd.pos, "'continue' outside loop")
		}
		top := &ck_loops[len(ck_loops) - 1]
		top.cont = ck_flow_merge(top.cont, ck_flow)
		ck_flow.dead = true
	case .Pass:
	case .Return:
		if ck_cur_func == 0 {
			fatal(nd.pos, "'return' outside function")
		}
		if nd.a != 0 && nodes[nd.a].kind != .None_Lit && ck_funcs[ck_cur_fi].method != 0 && cmethods[ck_funcs[ck_cur_fi].method].is_init {
			fatal(nd.pos, "'__init__' must not return a value")
		}
		if .Generator in nodes[ck_cur_func].flags {
			// a generator's return value goes to StopIteration.value; the function itself returns the generator (a Value)
			if nd.a != 0 {
				ck_expr(nd.a, false)
			}
		} else if ck_funcs[ck_cur_fi].inferred {
			vt := TY_NONE
			if nd.a != 0 {
				vt = ck_expr(nd.a, false)
			}
			ck_ret_note(vt)
		} else if nd.a == 0 {
			if ck_cur_ret != TY_NONE && ck_cur_ret != TY_VALUE {
				ck_force_ret_value()
			}
		} else {
			vt := ck_expr(nd.a, false)
			if vt == TY_VALUE && w_plan_ret_width[nd.pos] {
				ck_force_ret_value()
			} else {
				stored, grow := ck_slot_store(ck_cur_ret, vt, ck_funcs[ck_cur_fi].ret_allowed)
				if !stored {
					ck_force_ret_value()
				} else if grow != 0 {
					ck_grow_ret(grow)
				}
			}
		}
		ck_flow.dead = true
	case .Assert:
		ck_cond(nd.a)
		if nd.b != 0 {
			ck_expr(nd.b, false)
		}
		// `assert False` (or any constant false test) never completes: a function may end with it, like CPython's flow
		test := nodes[nd.a]
		known, value := ck_const_cond(nd.a)
		if (known && !value) || (test.kind == .Bool_Lit && test.a == 0) || test.kind == .None_Lit || (test.kind == .Int_Lit && node_i64(test) == 0) {
			ck_flow.dead = true
		}
	case .Raise:
		if nd.a != 0 {
			ck_expr(nd.a, false)
		}
		if nd.b != 0 {
			ck_expr(nd.b, false)
		}
		ck_flow.dead = true
	case .Try:
		// What the handlers and the finally list may find assigned: only what was assigned before the `try` (the body may
		// have raised anywhere), but every name assigned in it may be assigned.
		for blk in ck_try_blocks(nd) {
			ck_loop_prescan(blk)
		}
		entry := ck_flow_clone(ck_flow)
		ck_block(nd.a)
		after_body := ck_flow
		result := ck_flow_new(true)
		for h in list_get(nd.b) {
			hn := nodes[h]
			ck_flow = ck_flow_clone(entry)
			if hn.a != 0 {
				ck_expr(hn.a, false)
			}
			ck_block(hn.c)
			result = ck_flow_merge(result, ck_flow)
		}
		ck_flow = after_body
		if nd.c != 0 {
			ck_block(nd.c)
		}
		result = ck_flow_merge(result, ck_flow)
		if nd.d == 0 {
			ck_flow = result
		} else {
			ck_flow = ck_flow_merge(entry, result)
			ck_block(nd.d)
			fin_out := ck_flow
			if result.dead || fin_out.dead {
				ck_flow = ck_flow_new(true)
			} else {
				ck_flow = result
				ck_bits_or(&ck_flow.must, fin_out.must)
				ck_bits_or(&ck_flow.may, fin_out.may)
				ck_flow.live = fin_out.live
			}
		}
	case .Del:
		for target in list_get(nd.a) {
			if nodes[target].kind == .Subscript {
				nodes[target].type = ck_subscript(target, .Del)
				ck_attach_pending(s)
			} else if nodes[target].kind == .Attribute {
				nodes[target].type = ck_attr_access(target, .Del)
			} else if nodes[target].kind == .Name {
				ck_del_name(target)
			} else {
				fatal(nodes[target].pos, "only an attribute or a subscript can be deleted")
			}
		}
	case .Import, .Import_From:
		if ck_cur_func != 0 || ck_depth != 0 {
			fatal(nd.pos, "import is only supported at the top level of the module (not inside a function or block)")
		}
	case .Class_Def:
		ck_class_def(s)
	case .Func_Def:
		if ck_cur_func != 0 || ck_depth != 0 {
			fatal(nd.pos, "nested function definitions are not supported: define functions at the top level of the module")
		}
		if ti, known := ck_tmpl_of_node[s]; known && ck_tmpls[ti].slot {
			// a def of a slot name assigns the global slot when it executes
			inst := ck_tmpl_dyn_inst(ti)
			ck_esc_add(ti)
			nodes[s].e = ck_insts[inst].sym
			ck_flow_set(&ck_flow, ck_tmpls[ti].slot_sym)
			ck_bound[ck_tmpls[ti].slot_sym] = true
		}
	case:
		fatal(nd.pos, "internal error: unexpected node in statement position")
	}
}

// Push the loop variable on the "provably >= 0" stack when its values are >= 0 and the body never
// reassigns it. Returns whether something was pushed.
ck_push_nonneg :: proc(nd: Node) -> bool {
	if !CK_POW_RANGE_VAR_NONNEG {
		return false
	}
	call := nodes[nd.b]
	args := list_get(call.b)
	provable := false
	switch len(args) {
	case 1:
		provable = true
	case 2:
		provable = ck_nonneg_expr(args[0])
	case 3:
		step_ok, step_is_float, step, _ := ck_const_num(args[2])
		if step_ok && !step_is_float {
			if step > 0 {
				provable = ck_nonneg_expr(args[0])
			} else if step < 0 {
				stop_ok, stop_is_float, stop, _ := ck_const_num(args[1])
				provable = stop_ok && !stop_is_float && stop >= -1
			}
		}
	}
	if !provable || ck_assigns_name(nd.c, nodes[nd.a].a) {
		return false
	}
	append(&ck_nonneg, nodes[nd.a].b)
	return true
}

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

ck_is_intlike :: proc(t: Type_Id) -> bool {
	return t == TY_BOOL || t == TY_INT
}

ck_is_num :: proc(t: Type_Id) -> bool {
	return ck_mask(t) != 0
}

ck_op_text :: proc(op: Op) -> string {
	#partial switch op {
	case .Add:
		return "+"
	case .Sub:
		return "-"
	case .Mul:
		return "*"
	case .Div:
		return "/"
	case .Floor_Div:
		return "//"
	case .Mod:
		return "%"
	case .Pow:
		return "**"
	case .Neg:
		return "unary -"
	case .Pos:
		return "unary +"
	case .Shl:
		return "<<"
	case .Shr:
		return ">>"
	case .Bit_And:
		return "&"
	case .Bit_Or:
		return "|"
	case .Bit_Xor:
		return "^"
	case .Invert:
		return "unary ~"
	case .Mat_Mul:
		return "@"
	}
	return "?"
}
// Checks the expression n while a pending run-time error of an earlier operand is set aside, so the error is not attached to n's node.
ck_expr_keep_pending :: proc(n: u32) -> Type_Id {
	had, saved := ck_has_pending, ck_pending
	ck_has_pending = false
	t := ck_expr(n, false)
	if had {
		ck_pending, ck_has_pending = saved, true
	}
	return t
}

// Like ck_terr, but a specialised copy raises `kind` with CPython's own text `py_msg` at run time. A program that is
// rejected at compile time gets the message of `format` (the canopy wording, which can say why).
ck_terr_py :: proc(pos: u32, kind: string, py_msg: string, format: string, args: ..any) -> Type_Id {
	if ck_strict && ck_spec {
		if !ck_has_pending {
			ck_pending = Ck_Rt_Error{kind = kind, message = py_msg}
			ck_has_pending = true
		}
		return TY_VALUE
	}
	return ck_terr(pos, format, ..args)
}

// `<`, `<=`, `>`, `>=` as CPython prints them in "'<' not supported between instances of".
ck_cmp_text :: proc(op: Op) -> string {
	#partial switch op {
	case .Lt:
		return "<"
	case .Le:
		return "<="
	case .Gt:
		return ">"
	case .Ge:
		return ">="
	}
	return "?"
}

// str, list and tuple: the types that repeat (`seq * n`) and concatenate with their own type.
ck_is_seq_type :: proc(t: Type_Id) -> bool {
	#partial switch types[t].kind {
	case .Str, .List, .Tuple:
		return true
	}
	return false
}

// CPython's text for `del x[key]` on a type that cannot do it. A type with sequence slots (str, tuple, set, frozenset, bytes, range) says
// "doesn't" when the key is an index (an int or a bool), "does not" for any other key (a slice, a str, a list, ...); any other type
// (int, float, bool, NoneType) always says "does not".
ck_no_item_deletion :: proc(t: Type_Id, index_key: bool) -> string {
	name := ck_pyname(t)
	if index_key && (name == "str" || name == "tuple" || name == "set" || name == "frozenset" || name == "bytes" || name == "range") {
		return fmt.aprintf("'%s' object doesn't support item deletion", name)
	}
	return fmt.aprintf("'%s' object does not support item deletion", name)
}

// The error of `del x[key]` when x cannot delete items. The wording depends on the key, so a key of unknown type is refused.
ck_del_error :: proc(pos: u32, t: Type_Id, key: Type_Id) -> Type_Id {
	if key == TY_VALUE {
		fatal(pos, "del of an item of a %s by a key of unknown type is not supported: python3 words the error by the key", ck_pyname(t))
	}
	return ck_terr(pos, "%s", ck_no_item_deletion(t, ck_is_index(key)))
}

// Set while ck_aug_binary_type checks the operator of an augmented assignment (`a += b` says `+=` and extends a list).
ck_in_aug: bool

ck_aug_binary_type :: proc(op: Op, lt, rt: Type_Id, lhs, rhs: u32, pos: u32) -> Type_Id {
	if op == .Add && types[lt].kind == .List && (rt == TY_STR || rt == TY_SET || types[rt].kind == .Tuple || types[rt].kind == .Dict) {
		return lt // `xs += iterable` extends the list with the items of any iterable
	}
	if op == .Bit_Or && types[lt].kind == .Dict {
		rk := types[rt].kind
		if rt == lt || rk == .Int || rk == .Float || rk == .Bool || rk == .None {
			return lt // `d |= x` is `d.update(x)` in place; a dict of the same type merges, a non-iterable raises TypeError at run time
		}
		if ((types[lt].a == TY_VALUE || types[lt].a == 0) && (types[lt].b == TY_VALUE || types[lt].b == 0) && rt == TY_VALUE) || ld_pos_is_lib_or_tp(pos) {
			return lt
		}
		fatal(pos, "|= on a dict needs a dict of the same type on the right (or a number, bool or None, which raises TypeError at run time): the compiler cannot check that another mapping or iterable of pairs holds keys and values of this dict's types")
	}
	ck_in_aug = true
	res := ck_binary_type(op, lt, rt, lhs, rhs, pos)
	ck_in_aug = false
	return res
}

// A binary operator on operand types that cannot take it: CPython's TypeError text for them.
ck_bad_operands :: proc(op: Op, lt, rt: Type_Id, pos: u32) -> Type_Id {
	ln := ck_pyname(lt)
	rn := ck_pyname(rt)
	sym := ck_op_text(op)
	msg := ""
	#partial switch op {
	case .Add:
		if ck_is_seq_type(lt) {
			if ck_in_aug && types[lt].kind == .List {
				msg = fmt.aprintf("'%s' object is not iterable", rn)
			} else {
				msg = fmt.aprintf("can only concatenate %s (not \"%s\") to %s", ln, rn, ln)
			}
		}
	case .Mul:
		if ck_is_seq_type(lt) {
			msg = fmt.aprintf("can't multiply sequence by non-int of type '%s'", rn)
		} else if ck_is_seq_type(rt) {
			msg = fmt.aprintf("can't multiply sequence by non-int of type '%s'", ln)
		}
	case .Pow:
		sym = "**=" if ck_in_aug else "** or pow()"
	}
	if msg == "" {
		if ck_in_aug && op != .Pow {
			sym = fmt.aprintf("%s=", sym)
		}
		msg = fmt.aprintf("unsupported operand type(s) for %s: '%s' and '%s'", sym, ln, rn)
	}
	return ck_terr(pos, "%s", msg)
}

// Value of an int/float literal, looking through unary + and -.
ck_const_num :: proc(n: u32) -> (ok: bool, is_float: bool, iv: i64, fv: f64) {
	neg := false
	cur := n
	for nodes[cur].kind == .Unary {
		#partial switch nodes[cur].op {
		case .Neg:
			neg = !neg
		case .Pos:
		case:
			return
		}
		cur = nodes[cur].a
	}
	#partial switch nodes[cur].kind {
	case .Int_Lit:
		if .Big_Lit in nodes[cur].flags {
			return // beyond int64: none of the 64-bit constant rules applies
		}
		v := node_i64(nodes[cur])
		if neg {
			if v == min(i64) {
				return
			}
			v = -v
		}
		return true, false, v, 0
	case .Float_Lit:
		if .Imag_Lit in nodes[cur].flags {
			return
		}
		f := node_f64(nodes[cur])
		if neg {
			f = -f
		}
		return true, true, 0, f
	}
	return
}

// A constant for the `**` rules: one numeric literal, or one unary minus applied to one numeric literal
// (the parser drops brackets). `x ** --2.0` and `x ** (1 + 1)` are not constants.
ck_pow_const :: proc(n: u32) -> (ok: bool, is_float: bool, iv: i64, fv: f64) {
	nd := nodes[n]
	if nd.kind == .Int_Lit || nd.kind == .Float_Lit {
		if nd.kind == .Float_Lit && .Imag_Lit in nd.flags {
			return
		}
		return ck_const_num(n)
	}
	if nd.kind == .Unary && nd.op == .Neg {
		operand := nodes[nd.a]
		// The parser folds `-2` into Int_Lit(-2): a Neg of a negative int literal is a second minus sign.
		if (operand.kind == .Float_Lit && .Imag_Lit not_in operand.flags) || (operand.kind == .Int_Lit && node_i64(operand) >= 0) {
			return ck_const_num(n)
		}
	}
	return
}

// An int expression that provably cannot be negative.
ck_nonneg_expr :: proc(n: u32) -> bool {
	nd := nodes[n]
	if nd.type == TY_BOOL {
		return true
	}
	if const_ok, const_is_float, iv, _ := ck_pow_const(n); const_ok {
		return !const_is_float && iv >= 0
	}
	if !CK_POW_RANGE_VAR_NONNEG || !ck_is_intlike(nd.type) {
		return false
	}
	#partial switch nd.kind {
	case .Call:
		return CK_POW_EXTENDED_NONNEG && (nd.builtin == .Len || nd.builtin == .Abs)
	case .Name:
		for sym in ck_nonneg {
			if sym == nd.b {
				return true
			}
		}
	case .Binary:
		if !CK_POW_EXTENDED_NONNEG {
			return false
		}
		#partial switch nd.op {
		case .Add, .Mul, .Floor_Div:
			return ck_nonneg_expr(nd.a) && ck_nonneg_expr(nd.b)
		case .Mod:
			divisor_ok, divisor_is_float, divisor, _ := ck_const_num(nd.b)
			return divisor_ok && !divisor_is_float && divisor > 0
		}
	}
	return false
}

ck_pow_type :: proc(lt, rt: Type_Id, lhs, rhs: u32, pos: u32) -> Type_Id {
	am := ck_mask(lt)
	bm := ck_mask(rt)
	result := ck_arith_mask(am, bm)
	if result & NUM_FLOAT == 0 {
		// Only ints and bools: an exponent that is not provably >= 0 may give a float (int ** negative int), never a complex number, so the
		// result is a Num (int or float, decided at run time: rt_num_pow); a provably non-negative exponent keeps the exact int result.
		if !ck_nonneg_expr(rhs) {
			return type_num(result | NUM_FLOAT)
		}
		return type_num(result)
	}
	if !CK_POW_FLOAT_ANY {
		base_ok := false
		if base_const, base_is_float, base_int, base_float := ck_pow_const(lhs); base_const {
			base_ok = base_int >= 0 if !base_is_float else base_float >= 0
		}
		exponent_ok := false
		if exp_const, exp_is_float, _, exp_float := ck_pow_const(rhs); exp_const {
			exponent_ok = !exp_is_float || math.floor(exp_float) == exp_float
		}
		if !base_ok && !exponent_ok {
			if ld_pos_is_lib_or_tp(pos) {
				return TY_VALUE
			}
			return ck_unsupported(pos, "** with a float operand needs a non-negative literal base or a constant whole-number exponent (a negative base with a fractional exponent is a complex number in Python)")
		}
	}
	return type_num(result)
}
// `a ** b` with a Value operand: the static types do not tell whether the run-time tags make a complex result (a
// negative base with a fractional float exponent: Python returns a complex number, canopy has none). The proofs are the
// ones of the static float `**` rule, plus an exponent that cannot be a float at all (int, bool or a Num without the
// float tag: the result is then an int or a float, never complex), and a base that is `abs(...)` or `len(...)`.
ck_dyn_pow_ok :: proc(rt: Type_Id, lhs, rhs: u32) -> bool {
	if ck_is_index(rt) {
		return true
	}
	if exp_const, exp_is_float, _, exp_float := ck_pow_const(rhs); exp_const && (!exp_is_float || math.floor(exp_float) == exp_float) {
		return true
	}
	if base_const, base_is_float, base_int, base_float := ck_pow_const(lhs); base_const {
		return base_int >= 0 if !base_is_float else base_float >= 0
	}
	base := nodes[lhs]
	if base.kind == .Call && (base.builtin == .Abs || base.builtin == .Len) {
		return true
	}
	return ck_nonneg_expr(lhs)
}

// A binary operation with a Value or container operand: dynamic at run time (rt_val_<op>).
ck_dyn_binary :: proc(op: Op, lt, rt: Type_Id, pos: u32) -> Type_Id {
	lk := types[lt].kind
	rk := types[rt].kind
	if op == .Bit_Or && lk == .Dict && rk == .Dict {
		return TY_VALUE // dict | dict: a new dict (rt_val_or)
	}
	if lt == TY_SET || rt == TY_SET {
		// set | set, set & set, set - set, set ^ set (frozensets too): a set; anything else with a Value is decided at run time
		if (op == .Bit_Or || op == .Bit_And || op == .Sub || op == .Bit_Xor) && (lt == TY_SET || lt == TY_VALUE) && (rt == TY_SET || rt == TY_VALUE) {
			return TY_SET if lt == TY_SET && rt == TY_SET else TY_VALUE
		}
		if lt == TY_VALUE || rt == TY_VALUE {
			return TY_VALUE
		}
		return ck_bad_operands(op, lt, rt, pos)
	}
	if lt == TY_COMPLEX || rt == TY_COMPLEX {
		if (op == .Add || op == .Sub || op == .Mul || op == .Div || op == .Pow) && (lt == TY_COMPLEX || ck_mask(lt) != 0) && (rt == TY_COMPLEX || ck_mask(rt) != 0) {
			return TY_COMPLEX
		}
		return TY_VALUE
	}
	if lt == TY_VALUE || rt == TY_VALUE || lk == .Instance || rk == .Instance {
		return TY_VALUE
	}
	#partial switch op {
	case .Add:
		if lt == rt && (lk == .List || lk == .Tuple) {
			return lt
		}
	case .Mul:
		if (lk == .List || lk == .Tuple) && ck_is_index(rt) {
			return lt
		}
		if (rk == .List || rk == .Tuple) && ck_is_index(lt) {
			return rt
		}
	}
	return ck_bad_operands(op, lt, rt, pos)
}

ck_binary_type :: proc(op: Op, lt, rt: Type_Id, lhs, rhs: u32, pos: u32) -> Type_Id {
	if lt == TY_INVALID || rt == TY_INVALID {
		return TY_INVALID
	}
	if op == .Mat_Mul && !ck_is_dyn(lt) && !ck_is_dyn(rt) {
		return ck_bad_operands(op, lt, rt, pos)
	}
	if op == .Mod && lt == TY_STR {
		// printf-style formatting: the result is a str whatever the right operand is (a tuple is the argument list, a
		// dict serves %(name)s); it is boxed and handed to rt_str_format, the code Value % x reaches by tag too
		#partial switch types[rt].kind {
		case .None, .Bool, .Int, .Float, .Str, .Num, .Value, .List, .Dict, .Tuple, .Instance, .Class_Obj:
			return TY_STR
		}
	}
	if ck_is_dyn(lt) || ck_is_dyn(rt) {
		if op == .Pow && (lt == TY_VALUE || rt == TY_VALUE) && lt != TY_COMPLEX && rt != TY_COMPLEX && !ck_dyn_pow_ok(rt, lhs, rhs) && !ld_pos_is_lib_or_tp(pos) {
			return ck_unsupported(pos, "** with a Value operand needs a non-negative literal base, an int exponent or a constant whole-number exponent (a negative base with a fractional float exponent is a complex number in Python)")
		}
		return ck_dyn_binary(op, lt, rt, pos)
	}
	am := ck_mask(lt)
	bm := ck_mask(rt)
	#partial switch op {
	case .Shl, .Shr, .Bit_And, .Bit_Or, .Bit_Xor:
		ints := NUM_INT | NUM_BOOL
		if am == 0 || bm == 0 || am & ~ints != 0 || bm & ~ints != 0 {
			return ck_bad_operands(op, lt, rt, pos)
		}
		if op == .Shl || op == .Shr {
			return TY_INT
		}
		result: u32
		if am & NUM_BOOL != 0 && bm & NUM_BOOL != 0 {
			result |= NUM_BOOL
		}
		if am & NUM_INT != 0 || bm & NUM_INT != 0 {
			result |= NUM_INT
		}
		return type_num(result)
	}
	if lt == TY_STR || rt == TY_STR {
		if lt == TY_STR && rt == TY_STR && op == .Add {
			return TY_STR
		}
		if op == .Mul && ((lt == TY_STR && (rt == TY_INT || rt == TY_BOOL)) || ((lt == TY_INT || lt == TY_BOOL) && rt == TY_STR)) {
			return TY_STR
		}
		// str * Num (a declared int slot that a bool or int reaches, or a float one): dynamic, a float tag is a run-time TypeError
		if op == .Mul && ((lt == TY_STR && types[rt].kind == .Num) || (types[lt].kind == .Num && rt == TY_STR)) {
			return TY_VALUE
		}
		return ck_bad_operands(op, lt, rt, pos)
	}
	if am == 0 || bm == 0 {
		return ck_bad_operands(op, lt, rt, pos)
	}
	#partial switch op {
	case .Add, .Sub, .Mul, .Floor_Div, .Mod:
		return type_num(ck_arith_mask(am, bm))
	case .Div:
		return TY_FLOAT
	case .Pow:
		return ck_pow_type(lt, rt, lhs, rhs, pos)
	}
	fatal(pos, "internal error: bad binary operator")
}

ck_expr :: proc(n: u32, cond: bool) -> Type_Id {
	nd := nodes[n]
	ty: Type_Id
	view_ok := ck_view_ok || cond
	ck_view_ok = false
	nodes[n].flags -= {.Rt_Error}
	#partial switch nd.kind {
	case .Int_Lit:
		ty = TY_INT
	case .Float_Lit:
		ty = TY_COMPLEX if .Imag_Lit in nd.flags else TY_FLOAT
	case .Str_Lit:
		ty = TY_STR
	case .Bool_Lit:
		ty = TY_BOOL
	case .None_Lit:
		ty = TY_NONE
	case .Name:
		ty = ck_name_read(n)
	case .Unary:
		ty = ck_unary(nd)
	case .Binary:
		if nd.op == .Bit_Or && ck_pep604_type_expr(nd.a) && ck_pep604_type_expr(nd.b) && !ld_pos_is_lib_or_tp(nd.pos) && !ld_typing_loaded {
			fatal(nd.pos, "PEP 604 union types ('X | Y') are only supported in annotations; canopy has no types.UnionType at run time")
		}
		lt := ck_expr(nd.a, false)
		rt := ck_expr(nd.b, false)
		ty = ck_binary_type(nd.op, lt, rt, nd.a, nd.b, nd.pos)
	case .Bool_Op:
		ty = ck_bool_op(n, nd, cond)
	case .Compare:
		ty = ck_compare(nd, cond)
	case .If_Exp:
		ck_cond(nd.a)
		entry := ck_flow_clone(ck_flow) if have_walrus else Ck_Flow{}
		tt := ck_expr(nd.b, false)
		after_then := ck_flow
		if have_walrus {
			ck_flow = entry
		}
		ft := ck_expr(nd.c, false)
		if have_walrus {
			ck_flow = ck_flow_merge(after_then, ck_flow)
		}
		ty = ck_vjoin(tt, ft)
	case .Call:
		ty = ck_call(n)
	case .List_Display, .Tuple_Display:
		for element in list_get(nd.a) {
			ck_expr(nodes[element].a if nodes[element].kind == .Starred else element, false)
		}
		ty = TY_LIST if nd.kind == .List_Display else TY_TUPLE
	case .Set_Display:
		for element in list_get(nd.a) {
			ck_expr(nodes[element].a if nodes[element].kind == .Starred else element, false)
		}
		ty = TY_SET
	case .Dict_Display:
		words := list_get(nd.a)
		for i := 0; i + 1 < len(words); i += 2 {
			kt := ck_expr(words[i], false)
			ck_expr(words[i + 1], false)
			if kt == TY_LIST || kt == TY_DICT {
				ck_terr(nodes[words[i]].pos, "unhashable type: '%s'", type_name(kt))
			}
		}
		ty = TY_DICT
	case .Subscript:
		ty = ck_subscript(n, .Load)
	case .Slice:
		for part in ([3]u32{nd.a, nd.b, nd.c}) {
			if part != 0 {
				ck_expr(part, false)
			}
		}
		ty = TY_VALUE
	case .Attribute:
		ty = ck_attribute(n)
	case .List_Comp:
		ty = ck_comp(n)
		if nd.c == 1 {
			ty = TY_SET
		} else if nd.c == 2 {
			ty = TY_DICT
		}
	case .Gen_Exp:
		fatal(nd.pos, "a generator expression is only supported as the sole argument of sum(), min(), max(), any(), all(), list(), tuple(), set(), frozenset() or sorted(): canopy fuses it into that call's loop and has no generator objects yet, so it cannot be stored, returned, passed to a function or advanced with next()")
	case .Lambda:
		ty = ck_lambda(n)
	case .Walrus:
		ty = ck_walrus(n)
	case .Ellipsis_Lit:
		ty = TY_VALUE
	case .Super:
		ck_super_prepare(n)
		ty = TY_VALUE
	case .Starred:
		fatal(nd.pos, "a starred expression is only supported as an assignment or for-loop target (`a, *rest = xs`)")
	case:
		fatal(nd.pos, "internal error: statement node in expression position")
	}
	if ty == TY_VIEW && !view_ok {
		if ld_pos_is_lib_or_tp(nd.pos) {
			ty = TY_VALUE
		} else {
			ty = ck_unsupported(nd.pos, "a dict view (keys(), values(), items()) may only be iterated, passed to len/list/tuple/sum/min/max/str/repr/bool/print, tested with 'in' or ==, or assigned to a plain variable: set operators and ordering comparisons on views are not supported (canopy has no set type), and a view cannot be stored in a container, field or declared variable, passed to a function, returned or used in any other operator")
		}
	}
	if ck_attach_pending(n) || .Rt_Error in nodes[n].flags {
		ty = TY_VALUE
	}
	nodes[n].type = ty
	return ty
}

// ---------------------------------------------------------------------------
// Containers: subscripts, attributes, comprehensions, iteration
// ---------------------------------------------------------------------------

// A slice bound or step: an int-like value or a Value.
ck_slice_part :: proc(part: u32) {
	pt := ck_expr(part, false)
	if pt != TY_INVALID && pt != TY_VALUE && !ck_is_index(pt) {
		ck_terr_py(nodes[part].pos, "TypeError", "slice indices must be integers or have an __index__ method", "slice indices must be integers or None or have an __index__ method (got %s)", type_name(pt))
	}
}

// `x[i]`, `x[a:b:c]`, as a load, a store target, an augmented-assignment target or a `del` target.
ck_subscript :: proc(n: u32, mode: Ck_Sub_Mode) -> Type_Id {
	nd := nodes[n]
	if ck_is_globals_call(nd.a) {
		return ck_globals_subscript(n, mode)
	}
	if ck_is_sys_argv(nd.a) {
		ck_sys_argv_subscript(n, mode)
	}
	ot := ck_expr(nd.a, false)
	idx := nodes[nd.b]
	if idx.kind == .Slice {
		for part in ([3]u32{idx.a, idx.b, idx.c}) {
			if part != 0 {
				ck_slice_part(part)
			}
		}
		nodes[nd.b].type = TY_INVALID
		if ot == TY_INVALID {
			return TY_INVALID
		}
		if mode != .Load {
			return ck_slice_target(nd, ot, mode)
		}
		#partial switch types[ot].kind {
		case .Str:
			return TY_STR
		case .List:
			return TY_LIST
		case .Tuple:
			return TY_TUPLE
		case .Value:
			return TY_VALUE
		case .Dict:
			return TY_VALUE // a slice is a hashable key since Python 3.12: the runtime looks it up (KeyError: slice(1, 2, None))
		}
		return ck_terr(nd.pos, "'%s' object is not subscriptable", ck_pyname(ot))
	}
	it := ck_expr(nd.b, false)
	if ot == TY_INVALID || it == TY_INVALID {
		return TY_INVALID
	}
	#partial switch types[ot].kind {
	case .Str:
		if mode == .Del {
			return ck_del_error(nd.pos, ot, it)
		}
		if mode != .Load {
			if mode == .Aug {
				// `s[k] += v`: python3 reads s[k] first, so a bad key is the error; a good key fails later, with an error that depends on the value
				if !ck_is_index(it) && it != TY_VALUE {
					return ck_terr(nodes[nd.b].pos, "string indices must be integers, not '%s'", ck_pyname(it))
				}
				fatal(nd.pos, "augmented assignment to an item of a str is not supported: python3 reads the item first and the error then depends on its value")
			}
			return ck_terr(nd.pos, "'str' object does not support item assignment")
		}
		if !ck_is_index(it) && it != TY_VALUE {
			return ck_terr(nodes[nd.b].pos, "string indices must be integers, not '%s'", ck_pyname(it))
		}
		return TY_STR
	case .List, .Tuple:
		if types[ot].kind == .Tuple && mode == .Del {
			return ck_del_error(nd.pos, ot, it)
		}
		if types[ot].kind == .Tuple && mode != .Load {
			if mode == .Aug {
				if !ck_is_index(it) && it != TY_VALUE {
					return ck_terr(nodes[nd.b].pos, "tuple indices must be integers or slices, not %s", ck_pyname(it))
				}
				fatal(nd.pos, "augmented assignment to an item of a tuple is not supported: python3 reads the item first and the error then depends on its value")
			}
			return ck_terr(nd.pos, "'tuple' object does not support item assignment")
		}
		if !ck_is_index(it) && it != TY_VALUE {
			return ck_terr(nodes[nd.b].pos, "%s indices must be integers or slices, not %s", type_name(ot), ck_pyname(it))
		}
		return TY_VALUE
	case .Dict:
		if it == TY_LIST || it == TY_DICT {
			return ck_terr_py(nodes[nd.b].pos, "TypeError", fmt.aprintf("cannot use '%s' as a dict key (unhashable type: '%s')", type_name(it), type_name(it)), "unhashable type: '%s'", type_name(it))
		}
		return TY_VALUE
	case .Value:
		return TY_VALUE
	}
	if mode == .Del {
		return ck_del_error(nd.pos, ot, it)
	}
	if mode == .Store {
		return ck_terr(nd.pos, "'%s' object does not support item assignment", ck_pyname(ot))
	}
	return ck_terr(nd.pos, "'%s' object is not subscriptable", ck_pyname(ot))
}

// The only attribute access in this round: `type(x).__name__`.
ck_attribute :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	obj := nodes[nd.a]
	if alias, found := ck_module_alias_of(nd.a); found {
		ck_check_alias_use(nd.a)
		if alias.kind == .Native {
			if intern_get(alias.native) == "builtins" {
				aname := intern_get(nd.b)
				if aname == "eval" || aname == "exec" {
					ck_eval_used = true
					ck_mark_eval_globals()
				}
			}
			nodes[nd.a].b = 0
			nodes[nd.a].type = TY_INVALID
			nodes[n].d = ATTR_NATIVE
			nodes[n].c = alias.native
			if nodes[n].e != 2 {
				nodes[n].e = 1 if nodes[nd.a].a in native_hidden else 0 // 1: `from m import a` (ImportError if absent); 2: `from m import *` (skip OS-absent constants)
			}
			return TY_VALUE
		}
		if alias.kind == .Math {
			if cid, ok := math_const_from_name(nd.b); ok {
				nodes[nd.a].b = 0
				nodes[nd.a].type = TY_INVALID
				nodes[n].d = ATTR_MODULE_CONST
				nodes[n].c = 0
				nodes[n].e = u32(cid)
				return TY_FLOAT
			}
			if fn, ok := math_fn_from_name(nd.b); ok {
				if ld_pos_is_lib_or_tp(nd.pos) && ck_math_value_lambda(n, fn) {
					return ck_lambda(n)
				}
				name := math_fn_text(fn)
				fatal(nd.pos, "math function '%s' cannot be used as a value: call it as math.%s(...)", name, name)
			}
			fatal(nd.pos, "module 'math' has no attribute '%s' supported by canopy", intern_get(nd.b))
		}
	}
	if nd.b == u32(Name_Id.Dunder_Name) && obj.kind == .Call && nodes[obj.a].kind == .Name {
		sym := ck_lookup(nodes[obj.a].a, nodes[obj.a].pos)
		if symbols[sym].kind == .Builtin && symbols[sym].builtin == .Type {
			nodes[obj.a].b = sym
			nodes[obj.a].type = TY_INVALID
			nodes[nd.a].builtin = .Type
			args := ck_args(obj, "type", 1, 1)
			at := ck_expr(args[0], false)
			nodes[nd.a].type = TY_TYPE_OBJ
			nodes[n].c = 0
			if at != TY_INVALID {
				if known := ck_static_type_name(at); known != "" {
					nodes[n].c = intern(known)
				}
			}
			return TY_STR
		}
	}
	return ck_attr_access(n, .Load)
}

ck_is_range_call :: proc(n: u32) -> bool {
	nd := nodes[n]
	return nd.kind == .Call && nodes[nd.a].kind == .Name && nodes[nd.a].a == u32(Name_Id.Range) && !ck_call_is_ex(nd)
}

// An iterable (For.b, Comp_For.b, or the sole argument of list/tuple/sum/min/max): returns the type of its elements.
ck_iterable :: proc(it: u32, gen_ok: bool, what: string) -> Type_Id {
	nd := nodes[it]
	if ck_is_range_call(it) {
		ck_range_call(it)
		return TY_INT
	}
	if ck_is_iter_call(it) {
		ck_iter_call(it)
		return TY_VALUE
	}
	if nd.kind == .Gen_Exp {
		if !gen_ok {
			fatal(nd.pos, "a generator expression is only supported as the sole argument of sum(), min(), max(), any(), all(), list(), tuple(), set(), frozenset() or sorted(): canopy fuses it into that call's loop and has no generator objects yet, so it cannot be used as the iterable of a for loop, a comprehension, enumerate() or zip()")
		}
		ck_comp(it)
		nodes[it].type = TY_LIST
		return TY_VALUE
	}
	t := ck_expr_view(it, true)
	#partial switch types[t].kind {
	case .Invalid:
		return TY_INVALID
	case .Str:
		return TY_STR
	case .List, .Tuple, .Dict, .Value:
		return TY_VALUE
	}
	return ck_terr_py(nd.pos, "TypeError", fmt.aprintf("'%s' object is not iterable", ck_pyname(t)), "'%s' object is not iterable (in %s)", ck_pyname(t), what)
}

// A list comprehension or generator expression. The loop variables are local to it (Sym_Kind.Comp_Var).
ck_comp :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	mark := len(ck_comp_vars)
	entry: Ck_Flow
	has_entry := false
	prior_walrus: map[u32]bool
	if have_walrus {
		prior_walrus = make(map[u32]bool, 4, context.temp_allocator)
	}
	for clause, ci in list_get(nd.b) {
		cf := nodes[clause]
		elem := ck_iterable(cf.b, false, "a comprehension")
		if ci == 0 && have_walrus {
			entry = ck_flow_clone(ck_flow)
			has_entry = true
		}
		if ci > 0 && have_walrus {
			wt := make([dynamic]u32, 0, 2, context.temp_allocator)
			walrus_expr(cf.b, &wt)
			for w in wt {
				prior_walrus[nodes[w].a] = true
			}
		}
		ck_attach_pending(n)
		target := nodes[cf.a]
		if target.kind != .Name {
			fatal(target.pos, "comprehension targets must be plain names")
		}
		ck_check_reserved(target.a, target.pos, "use as a comprehension variable")
		if have_walrus && prior_walrus[target.a] {
			fatal(target.pos, "comprehension inner loop cannot rebind assignment expression target '%s'", intern_get(target.a))
		}
		csym := sym_add(Symbol{name = target.a, kind = .Comp_Var, type = elem, func = ck_cur_func, node = clause})
		nodes[clause].d = csym
		nodes[clause].type = TY_INVALID
		nodes[cf.a].b = csym
		nodes[cf.a].type = elem
		append(&ck_comp_vars, [2]u32{target.a, csym})
		for condition in list_get(cf.c) {
			ck_cond(condition)
			if have_walrus {
				wt := make([dynamic]u32, 0, 2, context.temp_allocator)
				walrus_expr(condition, &wt)
				for w in wt {
					prior_walrus[nodes[w].a] = true
				}
			}
		}
	}
	ck_expr(nd.a, false)
	resize(&ck_comp_vars, mark)
	if has_entry {
		ck_flow = ck_flow_merge(entry, ck_flow)
	}
	return TY_LIST
}

ck_unary :: proc(nd: Node) -> Type_Id {
	#partial switch nd.op {
	case .Not:
		ck_expr(nd.a, true)
		return TY_BOOL
	case .Neg, .Pos:
		ot := ck_expr(nd.a, false)
		if ot == TY_INVALID || ot == TY_VALUE || ot == TY_COMPLEX {
			return ot
		}
		m := ck_mask(ot)
		if m == 0 {
			return ck_terr(nd.pos, "bad operand type for %s: '%s'", ck_op_text(nd.op), ck_pyname(ot))
		}
		return type_num(ck_neg_mask(m))
	case .Invert:
		ot := ck_expr(nd.a, false)
		if ot == TY_INVALID || ot == TY_VALUE || ot == TY_COMPLEX {
			return ot
		}
		if ot == TY_INT {
			return TY_INT
		}
		m := ck_mask(ot)
		if m != 0 && m & NUM_FLOAT == 0 {
			return TY_INT
		}
		return ck_terr(nd.pos, "bad operand type for unary ~: '%s'", ck_pyname(ot))
	}
	fatal(nd.pos, "internal error: bad unary operator")
}

ck_bool_op :: proc(n: u32, nd: Node, cond: bool) -> Type_Id {
	lt := ck_expr(nd.a, cond)
	skipped := ck_flow_clone(ck_flow) if have_walrus else Ck_Flow{}
	rt := ck_expr(nd.b, cond)
	if have_walrus {
		ck_flow = ck_flow_merge(ck_flow, skipped)
	}
	if cond {
		nodes[n].flags += {.Cond}
		return TY_BOOL
	}
	nodes[n].flags -= {.Cond}
	word := "and" if nd.op == .And else "or"
	joined := ck_vjoin(lt, rt)
	if joined == TY_NONE {
		if !ck_strict {
			return TY_INVALID
		}
		fatal(nd.pos, "'%s' on None values is not supported when its value is used", word)
	}
	return joined
}

// One link `prev op cur` of a comparison chain.
// The names of the builtin types that read as class values (`type(x) is int`): the runtime's rt_type_<name>.
ck_type_class_name :: proc(name: u32) -> string {
	text := intern_get(name)
	switch text {
	case "int", "float", "bool", "str", "list", "dict", "tuple", "set", "frozenset", "bytes", "bytearray", "memoryview", "type",
	     "property", "classmethod", "staticmethod", "range", "frozendict", "complex", "super", "slice", "sentinel", "object", "map", "filter":
		return text
	case "__canopy_type":
		return "type"
	}
	return ""
}

ck_identity_kinds :: proc(t: Type_Id) -> u8 {
	// What a value of the static type may be among the types whose identity CPython decides by how the object was built:
	// 1 int, 2 float, 4 str, 8 tuple. A Num is an int or a float; a Value may be anything.
	#partial switch types[t].kind {
	case .Int:
		return 1
	case .Float:
		return 2
	case .Str:
		return 4
	case .Tuple:
		return 8
	case .Num:
		return 3
	case .Value:
		if t == TY_VIEW || t == TY_SET || t == TY_COMPLEX {
			return 0
		}
		return 15
	}
	return 0
}

// The class of a static type for `is`: 0 when the type is not one of the plain built-in ones (a Value, a Num, an instance, ...).
ck_identity_basic :: proc(t: Type_Id) -> int {
	switch t {
	case TY_NONE:
		return 1
	case TY_BOOL:
		return 2
	case TY_INT:
		return 3
	case TY_FLOAT:
		return 4
	case TY_STR:
		return 5
	case TY_LIST:
		return 6
	case TY_DICT:
		return 7
	case TY_TUPLE:
		return 8
	case TY_SET:
		return 9
	case TY_COMPLEX:
		return 10
	}
	return 0
}

// Operands whose static types differ can never be the same object, whatever CPython caches: `a is b` is False.
ck_identity_never :: proc(a, b: Type_Id) -> bool {
	ka := ck_identity_basic(a)
	kb := ck_identity_basic(b)
	if ka != 0 && kb != 0 {
		return ka != kb
	}
	// an instance of a class of the program is never a built-in value (no class derives from one)
	if ka != 0 && types[b].kind == .Instance {
		return true
	}
	if kb != 0 && types[a].kind == .Instance {
		return true
	}
	return false
}
ck_identity_object_name :: proc(n: u32) -> bool {
	nd := nodes[n]
	#partial switch nd.kind {
	case .Name:
		if cid, _ := ck_name_class(n); cid >= 0 {
			return true
		}
		if ck_type_class_name(nd.a) != "" {
			return true
		}
		if rtc_targets[nd.a] {
			return true
		}
		found, ok := ck_lookup_opt(nd.a, ld_pos_is_lib_or_tp(nd.pos), nd.pos)
		if !ok {
			if ld_pos_is_lib_or_tp(nd.pos) {
				return false
			}
			found = ck_lookup(nd.a, nd.pos)
		}
		return symbols[found].kind == .Func || symbols[found].kind == .Class
	case .Call:
		// type(x), or a call of a class: a class object, or an instance
		if nd.builtin == .Type {
			return true
		}
		if nodes[nd.a].kind == .Name {
			cid, _ := ck_name_class(nd.a)
			return cid >= 0
		}
	case .Attribute:
		return intern_get(nd.b) == "__class__"
	case .Lambda:
		return true
	}
	return false
}

ck_same_variable :: proc(l, r: u32) -> bool {
	return nodes[l].kind == .Name && nodes[r].kind == .Name && nodes[l].a == nodes[r].a
}
// A literal operand whose object CPython always caches, so that `x is <literal>` is True exactly when x equals it, whatever built x
// (checked against CPython 3.15.3): an int from -5 to 1024 (its small-int cache; 256 before 3.15), the empty str and the empty tuple. A 1-character
// str is not in this list: `'ab'.replace('ab', 'a')` and `'A'.lower()` build a new object.
ck_identity_fixed_literal :: proc(n: u32) -> bool {
	nd := nodes[n]
	#partial switch nd.kind {
	case .Int_Lit:
		v := node_i64(nd)
		return v >= -5 && v <= 1024
	case .Unary:
		if nd.op == .Neg && nodes[nd.a].kind == .Int_Lit {
			v := node_i64(nodes[nd.a])
			return v >= 0 && v <= 5
		}
	case .Str_Lit:
		return len(intern_get(nd.a)) == 0
	case .Tuple_Display:
		return nd.a == 0
	}
	return false
}

ck_identity_check :: proc(left: u32, lt: Type_Id, right: u32, rt: Type_Id) {
	if ck_same_variable(left, right) || ck_identity_never(lt, rt) {
		return
	}
	// CPython's own library code compares identities of objects it holds (`cls is Hashable`, `v is value`): it compiles as it is, with `rt_val_is`
	if ld_pos_is_lib_or_tp(nodes[left].pos) {
		return
	}
	if ck_identity_kinds(lt) & ck_identity_kinds(rt) == 0 {
		return
	}
	if ck_identity_fixed_literal(left) || ck_identity_fixed_literal(right) || ck_identity_object_name(left) || ck_identity_object_name(right) {
		return
	}
	// decided at the end of check(): the answer is exact unless both operands may hold an int, float, str or tuple (identity.odin)
	append(&ck_identity_pending, Ck_Identity{left, right, lt, rt})
}

// One link `prev op cur` of a comparison chain.
ck_compare_link :: proc(nd: Node, op: Op, prev_node: u32, prev: Type_Id, rhs: u32, cur: Type_Id) {
	#partial switch op {
	case .In, .Not_In:
		#partial switch types[cur].kind {
		case .Str:
			if prev != TY_STR && prev != TY_VALUE {
				ck_terr_py(nodes[rhs].pos, "TypeError", fmt.aprintf("'in <string>' requires string as left operand, not %s", ck_pyname(prev)), "'in' / 'not in' are only supported with str operands against a str (substring test), got %s and %s", type_name(prev), type_name(cur))
			}
		case .List, .Tuple, .Value:
		case .Dict:
			if prev == TY_LIST || prev == TY_DICT {
				ck_terr(nodes[rhs].pos, "cannot use '%s' as a dict key (unhashable type: '%s')", type_name(prev), type_name(prev))
			}
		case:
			ck_terr_py(nodes[rhs].pos, "TypeError", fmt.aprintf("argument of type '%s' is not a container or iterable", ck_pyname(cur)), "'in' / 'not in' are only supported with str, list, tuple, dict or unknown-type right operands (argument of type '%s' is not iterable)", ck_pyname(cur))
		}
	case .Is, .Is_Not:
		if nodes[prev_node].kind != .None_Lit && nodes[rhs].kind != .None_Lit {
			ck_identity_check(prev_node, prev, rhs, cur)
		}
	case .Eq, .Ne, .Lt, .Le, .Gt, .Ge:
		if ck_is_dyn(prev) || ck_is_dyn(cur) {
			return
		}
		numeric := ck_is_num(prev) && ck_is_num(cur)
		both_str := prev == TY_STR && cur == TY_STR
		none_eq := (op == .Eq || op == .Ne) && (prev == TY_NONE || cur == TY_NONE)
		// == / != between unrelated plain types is a constant False / True in Python (everywhere: it is not an ill-typed operation)
		unrelated_eq := op == .Eq || op == .Ne
		if !numeric && !both_str && !none_eq && !unrelated_eq {
			ck_terr_py(nodes[rhs].pos, "TypeError", fmt.aprintf("'%s' not supported between instances of '%s' and '%s'", ck_cmp_text(op), ck_pyname(prev), ck_pyname(cur)), "unsupported comparison between %s and %s: only numbers with numbers and str with str can be compared", type_name(prev), type_name(cur))
		}
	case:
		fatal(nd.pos, "internal error: bad comparison operator")
	}
}
// Whether operand k (0 = the first) of a comparison chain may be a dict view: the right operand of `in` / `not in`, or an
// operand of == / != (the other operators are the set comparisons of views, which canopy does not have).
ck_cmp_view_ok :: proc(ops: []u32, k: int) -> bool {
	if k >= 1 {
		before := Op(ops[(k - 1) * 2])
		if before != .Eq && before != .Ne && before != .In && before != .Not_In {
			return false
		}
	}
	if k * 2 < len(ops) {
		after := Op(ops[k * 2])
		if after != .Eq && after != .Ne {
			return false
		}
	}
	return true
}

ck_is_rich_operand :: proc(t: Type_Id) -> bool {
	#partial switch types[t].kind {
	case .Value, .Instance, .Class_Obj:
		return true
	}
	return false
}

ck_can_richcmp :: proc(op: Op, a, b: Type_Id) -> bool {
	#partial switch op {
	case .Eq, .Ne:
		return ck_is_rich_operand(a) || ck_is_rich_operand(b)
	case .Lt, .Le, .Gt, .Ge:
		if ck_is_rich_operand(a) || ck_is_rich_operand(b) {
			return true
		}
		ak, bk := types[a].kind, types[b].kind
		return (ak == .List && bk == .List) || (ak == .Tuple && bk == .Tuple)
	}
	return false
}

ck_compare :: proc(nd: Node, cond: bool) -> Type_Id {
	ops := list_get(nd.b)
	prev_node := nd.a
	prev := ck_expr_view(nd.a, ck_cmp_view_ok(ops, 0))
	first_link: Ck_Flow
	rich_dyn := false
	for i := 0; i + 1 < len(ops); i += 2 {
		op := Op(ops[i])
		rhs := ops[i + 1]
		cur := ck_expr_view(rhs, ck_cmp_view_ok(ops, i / 2 + 1))
		if have_walrus && i == 0 {
			first_link = ck_flow_clone(ck_flow)
		}
		if prev != TY_INVALID && cur != TY_INVALID {
			ck_compare_link(nd, op, prev_node, prev, rhs, cur)
			if !cond && ck_can_richcmp(op, prev, cur) {
				rich_dyn = true
			}
		}
		prev = cur
		prev_node = rhs
	}
	if have_walrus && len(ops) > 2 {
		ck_flow = ck_flow_merge(first_link, ck_flow)
	}
	return TY_VALUE if rich_dyn else TY_BOOL
}

// ---------------------------------------------------------------------------
// Calls
// ---------------------------------------------------------------------------

ck_call :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	callee := nodes[nd.a]
	if ck_call_is_ex(nd) {
		print_star := false
		if callee.kind == .Name {
			if ck_cbody_ns_sym != 0 && len(ck_comp_vars) == 0 {
				if _, found := ck_lookup_opt(callee.a, ld_pos_is_lib_or_tp(callee.pos), callee.pos); !found {
					return ck_dynamic_call(n)
				}
			}
			if ld_pos_is_lib_or_tp(callee.pos) {
				if _, found := ck_lookup_opt(callee.a, true, callee.pos); !found {
					return ck_dynamic_call(n)
				}
			}
			bsym := symbols[ck_lookup(callee.a, callee.pos)]
			if bsym.kind == .Builtin {
				if bsym.builtin == .Open || bsym.builtin == .Cls_Prepare || bsym.builtin == .Eval || bsym.builtin == .Exec || bsym.builtin == .Compile || bsym.builtin == .Dunder_Import || bsym.builtin == .Zip || bsym.builtin == .Min || bsym.builtin == .Max || (bsym.builtin == .Misc_Fn && ld_pos_is_lib_or_tp(callee.pos)) || ck_type_class_name(callee.a) != "" || bsym.builtin == .Exc_Class {
					if bsym.builtin == .Eval || bsym.builtin == .Exec {
						ck_eval_used = true
						ck_mark_eval_globals()
					}
					return ck_dynamic_call(n)
				}
				// print(*xs, sep=..., end=...) flattens the arguments at run time; `**d` could carry `file=` and `flush=`, which print() does not support
				print_star = bsym.builtin == .Print || (bsym.builtin == .Math_Fn && nd.c == 0 && module_call_info(bsym.node).variadic)
				kws := list_get(nd.c)
				for k := 0; k + 1 < len(kws); k += 2 {
					if kws[k] == 0 {
						print_star = false
					}
				}
				if !print_star {
					fatal(callee.pos, "star arguments (*xs or **d) in a call of the builtin '%s' are not supported: the builtin takes its arguments at compile time (only print(*xs) is)", intern_get(callee.a))
				}
			}
		} else if callee.kind == .Attribute && nd.c == 0 {
			if alias, found := ck_module_alias_of(callee.a); found && alias.kind == .Math {
				if fn, ok := math_fn_from_name(callee.b); ok && module_call_info(u32(fn)).variadic {
					print_star = true
				}
			}
		}
		if !print_star {
			return ck_dynamic_call(n)
		}
	}
	#partial switch callee.kind {
	case .Name:
		if ck_cbody_ns_sym != 0 && len(ck_comp_vars) == 0 {
			text := intern_get(callee.a)
			if !ck_has_prefix(text, "__canopy_") && !(callee.a in ld_display_names) {
				if sym, found := ck_lookup_opt(callee.a, ld_pos_is_lib_or_tp(callee.pos), callee.pos); !found {
					return ck_dynamic_call(n)
				} else if symbols[sym].kind == .Func || symbols[sym].kind == .Class {
					return ck_dynamic_call(n)
				}
			}
		}
		if ld_pos_is_lib_or_tp(callee.pos) {
			if _, found := ck_lookup_opt(callee.a, true, callee.pos); !found {
				return ck_dynamic_call(n)
			}
		}
		sym := ck_lookup(callee.a, callee.pos)
		s := symbols[sym]
		#partial switch s.kind {
		case .Builtin:
			if s.builtin == .Math_Fn {
				nodes[nd.a].b = sym
				nodes[n].builtin = .Math_Fn
				nodes[n].e = s.node
				return ck_module_call(n, s.node)
			}
			if s.builtin == .Math_Const {
				fatal(callee.pos, "'%s' is a float constant, not a function", intern_get(callee.a))
			}
			if s.builtin == .None {
				fatal(callee.pos, "'__name__' is a str, not a function")
			}
			nodes[nd.a].b = sym
			nodes[n].builtin = s.builtin
			return ck_builtin_call(n, s.builtin, intern_get(callee.a))
		case .Func:
			return ck_user_call(n, sym)
		case .Class:
			return ck_construct(n, sym)
		case .Global, .Local, .Param, .Comp_Var:
			return ck_dynamic_call(n)
		}
		fatal(callee.pos, "'%s' is a variable, not a function: only module-level functions and builtins can be called", intern_get(callee.a))
	case .Attribute:
		return ck_method_call(n)
	}
	return ck_dynamic_call(n)
}

// `recv.name(args)`: list.append, dict.keys/values/items, str.upper/lower, and the same names on a Value receiver.
// The set and frozenset methods and their result types: the ones that build a new set give a set.
ck_set_method :: proc(name: string) -> (Type_Id, bool) {
	switch name {
	case "copy", "union", "intersection", "difference", "symmetric_difference":
		return TY_SET, true
	case "add", "remove", "discard", "pop", "clear", "update", "intersection_update", "difference_update",
	     "symmetric_difference_update", "issubset", "issuperset", "isdisjoint":
		return TY_VALUE, true
	}
	return TY_INVALID, false
}

ck_method_call :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	callee := nodes[nd.a]
	text := intern_get(callee.b)
	if nodes[callee.a].kind == .Super {
		return ck_super_call(n)
	}
	if ck_is_sys_name(callee.a) {
		if callee.b == ck_nm.argv {
			fatal(callee.pos, "'sys.argv' is a list, not a function: it cannot be called, and only len(sys.argv), sys.argv[k] and sys.argv[k:...] with a literal k >= 1 are supported")
		}
		if ld_pos_is_lib_or_tp(callee.pos) || native_sys_has(text) {
			return ck_dynamic_call(n)
		}
		fatal(callee.pos, "'sys.%s(...)' is not supported: sys offers argv (only as len(sys.argv), sys.argv[k] or sys.argv[k:...] with a literal k >= 1) and %s", text, native_sys_list())
	}
	if alias, found := ck_module_alias_of(callee.a); found {
		ck_check_alias_use(callee.a)
		if alias.kind == .Native {
			return ck_dynamic_call(n)
		}
		if alias.kind == .Math {
			if fn, ok := math_fn_from_name(callee.b); ok {
				nodes[nd.a].type = TY_INVALID
				nodes[nd.a].c = 0
				nodes[n].builtin = .Math_Fn
				nodes[n].e = u32(fn)
				return ck_module_call(n, u32(fn))
			}
			if _, is_const := math_const_from_name(callee.b); is_const {
				fatal(nd.pos, "'math.%s' is a float constant, not a function", text)
			}
			fatal(nd.pos, "module 'math' has no attribute '%s' supported by canopy", text)
		}
	}
	if class_id, _ := ck_name_class(callee.a); class_id >= 0 && !classes[class_id].dyn {
		fatal(callee.pos, "calling '%s.%s(...)' through the class is not supported: call the method on an instance", intern_get(classes[class_id].display_name), text)
	}
	rt := ck_expr(callee.a, false)
	nodes[nd.a].type = TY_INVALID
	nodes[nd.a].c = 0
	nodes[n].builtin = .None
	if pybridge_enabled && rt != TY_INVALID && types[rt].kind == .Value {
		return ck_user_name_call(n)
	}
	if types[rt].kind == .Value && rt != TY_INVALID && native_receiver_has(callee.a, callee.b) {
		return ck_native_name_call(n)
	}
	if nd.c != 0 && (rt == TY_INVALID || types[rt].kind != .Instance) && !(text == "format" && rt == TY_STR) && !(text == "update" && rt == TY_DICT) {
		kw_params: []string
		if rt != TY_INVALID {
			kw_params, _ = tm_kw_params(types[rt].kind, text)
		}
		if kw_params == nil {
			if ck_is_user_name(callee.b) {
				if rt == TY_INVALID || types[rt].kind == .Value || ld_pos_is_lib_or_tp(nd.pos) {
					return ck_user_name_call(n)
				}
				fatal(nd.pos, "keyword arguments are not supported when calling '%s' on a receiver whose class is not known statically: the method is looked up by name at run time. Call it with positional arguments, or make the receiver's type known (an instance created in the same scope, or an annotation)", text)
			}
			if ld_pos_is_lib_or_tp(nd.pos) || (text == "replace" && (rt == TY_INVALID || types[rt].kind == .Value)) {
				return ck_user_name_call(n)
			}
			fatal(nd.pos, "%s() does not take keyword arguments", text)
		}
	}
	if rt != TY_INVALID && types[rt].kind == .Instance {
		return ck_instance_call(n, rt)
	}
	if rt == TY_SET {
		// a receiver that is statically a set or frozenset: the runtime checks the arity and the frozenset's smaller method list
		set_result, set_found := ck_set_method(text)
		if !set_found {
			fatal(nd.pos, "unsupported method '%s' of set: canopy implements add, remove, discard, pop, clear, update, copy, union, intersection, difference, symmetric_difference, the *_update forms, issubset, issuperset and isdisjoint", text)
		}
		for arg in list_get(nd.b) {
			ck_expr(arg, false)
		}
		nodes[n].d = u32(Method.Value_Method)
		return set_result
	}
	if rt == TY_COMPLEX {
		if text == "conjugate" {
			args := ck_args(nd, "conjugate", 0, 0)
			for arg in args {
				ck_expr(arg, false)
			}
			nodes[n].d = u32(Method.Value_Method)
			return TY_COMPLEX
		}
		for arg in list_get(nd.b) {
			ck_expr(arg, false)
		}
		nodes[n].d = u32(Method.Value_Method)
		return TY_VALUE
	}
	method := Method.None
	result := TY_INVALID
	nargs := 0
	switch text {
	case "append":
		method, result, nargs = .List_Append, TY_NONE, 1
	case "keys":
		method, result = .Dict_Keys, TY_VIEW
	case "values":
		method, result = .Dict_Values, TY_VIEW
	case "items":
		method, result = .Dict_Items, TY_VIEW
	case "upper":
		method, result = .Str_Upper, TY_STR
	case "lower":
		method, result = .Str_Lower, TY_STR
	}
	if rt == TY_INVALID {
		for arg in list_get(nd.b) {
			ck_expr(arg, false)
		}
		return TY_INVALID
	}
	ok := false
	#partial switch types[rt].kind {
	case .List:
		ok = method == .List_Append
	case .Dict:
		ok = method == .Dict_Keys || method == .Dict_Values || method == .Dict_Items
	case .Str:
		ok = method == .Str_Upper || method == .Str_Lower
	case .Value:
		is_view := method == .Dict_Keys || method == .Dict_Values || method == .Dict_Items
		if nodes[callee.a].kind == .Call && nodes[nodes[callee.a].a].kind == .Name {
			recv_fn := intern_get(nodes[nodes[callee.a].a].a)
			if strings.has_prefix(recv_fn, "__canopy_getmod_") || recv_fn == "__canopy_mkmod" {
				user_result := ck_user_name_call(n)
				return TY_VIEW if is_view && user_result != TY_INVALID else user_result
			}
		}
		if ck_is_user_name(callee.b) {
			if ck_unimpl_name(callee.b) && !ld_pos_is_lib_or_tp(nd.pos) {
				fatal(nd.pos, "method '%s' of a builtin type is not supported: a value of unknown type could hold a str, float or dict view whose '%s' is not implemented, even though a class of this program also defines '%s'", text, text, text)
			}
			user_result := ck_user_name_call(n)
			return TY_VIEW if is_view && user_result != TY_INVALID else user_result
		}
		ok = method != .None
		method = .Value_Method
		result = TY_VIEW if is_view else TY_VALUE
	}
	typed_call := false
	if !ok && rt != TY_INVALID {
		#partial switch types[rt].kind {
		case .List, .Dict, .Str, .Tuple, .Int, .Bool, .Float, .Num:
			if typed_result, found := tm_lookup(types[rt].kind, text); found {
				ok = true
				typed_call = true
				method = .Value_Method
				result = typed_result
			} else if tm_unimpl(types[rt].kind, text) {
				fatal(nd.pos, "unsupported method '%s' of %s: %s.%s is not implemented by canopy", text, ck_pyname(rt), ck_pyname(rt), text)
			}
		case .Value:
			if rt != TY_VIEW && tm_implemented_anywhere(text) {
				ok = true
				typed_call = true
				method = .Value_Method
				result = TY_VALUE
			}
		}
	}
	if !ok {
		if ld_pos_is_lib_or_tp(nd.pos) {
			return ck_user_name_call(n)
		}
		if !ck_strict && !ck_unimpl_text(text) {
			// Receiver type may still widen on a later inference round (e.g. an imported dynamic singleton initially typed None); defer rejection to the final strict pass.
			return ck_user_name_call(n)
		}
		if ck_spec && ck_strict && (method != .None || tm_known_elsewhere(text)) {
			// P2: a method that exists for other types, on a receiver type that does not have it: AttributeError at run time
			for arg in list_get(nd.b) {
				ck_expr(arg, false)
			}
			ck_pending = Ck_Rt_Error{kind = "AttributeError", message = fmt.aprintf("'%s' object has no attribute '%s'", ck_pyname(rt), text)}
			ck_has_pending = true
			return TY_VALUE
		}
		fatal(nd.pos, "unsupported method '%s' of %s: a value of unknown type supports only list.append, dict.keys/values/items and str.upper/lower, and the types str, list, dict and tuple the methods that canopy implements for them", text, ck_pyname(rt))
	}
	if typed_call {
		tm_check_args(n, rt, text)
		nodes[n].d = u32(method)
		return result
	}
	args := ck_args(nd, text, nargs, nargs)
	for arg in args {
		ck_expr(arg, false)
	}
	nodes[n].d = u32(method)
	return result
}

ck_user_call :: proc(n: u32, sym: u32) -> Type_Id {
	nd := nodes[n]
	fname := intern_get(symbols[sym].name)
	nodes[n].builtin = .None
	nodes[n].d = 0
	nodes[n].f = 0
	nodes[n].flags -= {.Bad_Arity}
	ti := ck_sym_tmpl[sym]
	params := list_get(nodes[ck_tmpls[ti].node].b)
	nparams := len(params) / 3
	arg_types, unknown := ck_eval_call_args(nd)
	bind := ck_bind(nd, params, 0, fname)
	if bind.err != "" {
		// CPython raises the TypeError when the call executes (callbind.odin)
		nodes[n].flags += {.Bad_Arity}
		nodes[n].f = intern(bind.err)
		return TY_VALUE
	}
	ck_bind_defaults(n, &bind, params, &arg_types)
	for j in 0 ..< nparams {
		if bind.slot[j] != 0 && arg_types[bind.slot[j]] == TY_INVALID {
			unknown = true
		}
	}
	if unknown {
		if ck_strict {
			fatal(nd.pos, "internal error: the type of an argument of '%s' is not known", fname)
		}
		return TY_INVALID
	}
	// the instance: the static types of the arguments of the unannotated parameters (a missing argument: its default)
	key := make([]Type_Id, nparams, context.temp_allocator)
	for i in 0 ..< nparams {
		annotation, _ := param_split(params[3 * i + 1])
		if annotation != 0 {
			arg := bind.slot[i]
			if arg == 0 {
				continue // `*args` / `**kwargs`: the collection is built from the extra arguments
			}
			at := arg_types[arg]
			if at == TY_VALUE {
				if w_plan_arg_width[nodes[arg].pos] || bind.dflt[i] {
					key[i] = TY_VALUE
				}
			} else if at != TY_INVALID {
				declared := ck_annotation(annotation)
				fits, _ := ck_slot_store(declared, at, ck_allowed(declared))
				if !fits {
					key[i] = TY_VALUE
				}
			}
			continue
		}
		t := arg_types[bind.slot[i]]
		if t >= Type_Id(ck_types_mark) {
			t = TY_VALUE
		}
		key[i] = t
	}
	idx := ck_get_inst(ti, key)
	inst := ck_insts[idx]
	nodes[nd.a].b = inst.sym
	nodes[nd.a].type = symbols[inst.sym].type
	ftype := types[symbols[inst.sym].type]
	ptypes := list_get(ftype.b)
	callee_fn := ck_funcs[ck_func_of[inst.sym]]
	inst_params := list_get(nodes[inst.node].b)
	for i in 0 ..< nparams {
		annotation, _ := param_split(inst_params[3 * i + 1])
		if annotation == 0 {
			continue
		}
		arg := bind.slot[i]
		if arg == 0 {
			continue
		}
		arg_type := arg_types[arg]
		if key[i] == TY_VALUE {
			if ptypes[i] != u32(TY_VALUE) {
				ck_value_params[ck_key(inst.node, inst_params[3 * i])] = true
				ptypes[i] = u32(TY_VALUE)
				ck_changed = true
			}
			continue
		}
		stored, grow := ck_slot_store(Type_Id(ptypes[i]), arg_type, callee_fn.pallowed[i])
		if !stored {
			ck_value_params[ck_key(inst.node, inst_params[3 * i])] = true
			ptypes[i] = u32(TY_VALUE)
			ck_changed = true
			continue
		}
		if grow != 0 {
			ck_slot_masks[ck_key(inst.node, inst_params[3 * i])] = grow
			ptypes[i] = type_num(grow)
			ck_changed = true
		}
	}
	nodes[n].f = ck_plan(nd, bind)
	if ck_cur_func != 0 {
		calls := &ck_funcs[ck_cur_fi].calls
		known := false
		for c in calls^ {
			if c == inst.sym {
				known = true
			}
		}
		if !known {
			append(calls, inst.sym)
		}
	} else if !ck_flow.dead {
		ck_record_site(nd.pos, inst.sym, false)
	}
	return Type_Id(types[symbols[inst.sym].type].a)
}

/*
Checker output contract: classes (milestone 2)
=====================================================================================================================
Item 2 (classes) and item 7 (run-time changes of classes and names). Adds to the milestone-2 sections at the top of this file and
overrides them where they differ ("Attribute targets are compile errors", "Class_Def ... compile errors"). The tables and constants
are declared in common.odin (Class_Info, Class_Field, Class_Attr, Class_Method, classes[], cmethods[], ATTR_*, GLOBALS_ACCESS,
GLOB_*, Method.User_Direct / Construct, Builtin.Hasattr .. Globals, Node_Flag.Bad_Arity, Sym_Kind.Class / Method, Symbol.glob).
They describe the FINAL round of `check()` and are rebuilt (not appended to) in every round.

1. CLASSES
   * `class C:` at module level only (the parser rejects bases, keywords, decorators, nested classes). Body: `def` (a method), `pass`
     and a str expression statement (docstring). Everything else is a compile error (see 9).
   * cid = index in `classes` = order of the module-level Class_Def statements. Class_Def.c = cid, Class_Def.d = the class symbol,
     Class_Def.type = Class_Obj(cid). The Class_Def statement needs NO code at run time except what the runtime asks for (the
     class record is static; the emitter writes the rt_class descriptor and, when the statement executes, sets every method slot:
     rt_class_define in rt.h). Its position in the module-level statement order is the point where the methods become set.
   * Symbol kind Sym_Kind.Class: `ck_globals[name]`, symbols[s].node = the Class_Def node, .type = classes[cid].cls_type
     (Type_Kind.Class_Obj, a = cid). The static type of an instance is classes[cid].inst_type (Type_Kind.Instance, a = cid); its C
     type is `struct cls_<Name> *`. A class name is NEVER an expression value: it appears only (a) as the callee of `C(args)`,
     (b) as the object of an Attribute (`C.name`, `C.name = v`), (c) inside the type argument of isinstance. In those places the
     Name node has `b` = the class symbol and `type` = the Class_Obj type and the emitter must not evaluate it.
   * `classes[cid].fields[i]` is the instance field i (struct order); `.name` interned; every field has static type Value (P1: a
     read of a field has type Value, a store converts to Value). `.flag` = the field needs a present flag in the struct
     (uint8_t, set to 1 with every store, 0 after allocation: rt_obj_new zeroes the struct): the checker sets it unless the field is
     provably present from the end of the constructor on (see 3). A read of a field whose flag is 0 at run time raises
     `AttributeError: 'C' object has no attribute 'f'` (rt_attr_fail_obj). A field without a flag is always present.
     `.outside` = no method of the class assigns it: only code outside the class does (`p.label = 1`).
   * `classes[cid].cattrs[i]`: class attributes that are not methods (`Config.debug = True`); `.name` interned. Each has a present
     flag (runtime rt_cattr.present), so `hasattr` and reads before the first store behave like CPython.
   * `classes[cid].methods` = indexes into `cmethods` of the methods defined by `def`, in source order (each method name once).
     Class_Method: name, cls, node (the Func_Def node), sym (Sym_Kind.Method symbol), is_init, slot (see 6).
     `classes[cid].init` = cmethods index of __init__
     (0 = the class has none).
   * `classes[cid].by_name`: a computed-name setattr / delattr (or an attribute store / delete whose receiver has an unknown class)
     can reach the class: its instances may need the runtime's per-instance name table (hdr.extra); the emitter needs no static
     reaction except `all_flags`. `all_flags`: every field of the class has `flag` = true (a delete through a computed name can
     reach it: the runtime clears present flags only where a flag exists).

2. METHODS
   * A method is a Func_Def inside a class body, listed in cmethods (NOT in the module-level function tables of the specialisation
     part). Func_Def.e = the Method symbol, Func_Def.type = its Func type. The Func type has the receiver as parameter 0 (type
     inst_type of the class), then the other parameters; the parameter triples of the Func_Def carry the Param symbols (third word)
     as for functions; the locals / comprehension variables of the body have `func` = the Func_Def node. The emitter emits every
     method of every class (no reachability pruning), C name suggestion `py_<Class>_<method>`, first C parameter = the instance
     pointer.
   * Parameter types: the receiver is Instance(C) (any name; an annotation on it must be the class itself); an annotated parameter
     has its declared type (with the milestone-1 Num growth); an UNANNOTATED parameter has type TY_VALUE (a method has exactly one
     instance: the all-Value one; there is no per-argument-type copy of methods). Defaults: int / float / str / bool / None
     literals, optionally negated (the default node keeps its own type; the emitter converts it to the parameter type); missing
     trailing arguments take them (evaluate the default node, convert).
   * Return type: the declared annotation, else INFERRED = join of every `return e`, every bare `return` and, when the end of the
     body is reachable, None (ck_vjoin: equal -> that type, numeric masks -> Num, anything else -> TY_VALUE). A body that can fall
     off the end of a function whose type is Value returns None (`return rt_val_none();`). `__init__` has return type None (a
     `return value` in it is a compile error). Without an __init__ a class takes no arguments.
   * Special methods (`__str__`, `__eq__`, ...) other than __init__, decorators, class-body assignments (also `__slots__`),
     nested classes, a method without a receiver parameter, two methods of one name, and a name that is both a method and a field
     are compile errors.

3. WHICH FIELDS HAVE NO FLAG ("present from construction")
   A field f of class C is flag-free iff all of: (a) the top-level statement list of C.__init__ contains `self.f = <expr>` (a
   statement of exactly that form, one target) and every statement of the body BEFORE it either has the same form with a value that
   does not mention the receiver name, or does not mention the receiver name at all and contains no `return`; the value of the
   assignment itself does not mention the receiver; (b) no `del` / delattr can remove it: no `del x.f` with a receiver that may be a
   C instance, no computed-name delattr that can reach C. Everything else gets `flag`. (So `self.y = self.x + 1` before `self.x = 1`
   is correctly an AttributeError, and fields set only in other methods or from outside are flagged.)

4. EXPRESSIONS
   * Constructor `C(args)`: Call.a = Name (b = class symbol, type = Class_Obj, not evaluated); Call.d = u32(Method.Construct);
     Call.e = cid; Call.type = inst_type; Call.builtin = .None. Order: evaluate the arguments left to right (converting each to the
     parameter type of __init__ parameters 1..; a missing trailing argument takes the default), allocate (rt_obj_new with the class
     descriptor), run __init__ if the class has one (a direct C call of cmethods[classes[cid].init]), result = the instance.
     Keyword arguments are compile errors. A wrong number of arguments is NOT a compile error: the Call node gets
     Node_Flag.Bad_Arity; the emitter evaluates every argument, then `rt_fail("TypeError", ...)` with CPython's text
     (`C() takes no arguments`, `C.__init__() takes 3 positional arguments but 4 were given`,
     `C.__init__() missing 1 required positional argument: 'y'`); the result is never used.
   * Method call `o.m(args)` (Call.a = Attribute callee, never evaluated as a value, its `a` is the receiver expression):
       - receiver static type Instance(C), `m` is a method of C defined by `def`, not a slot (6), and not also a field/cattr of C:
         Call.d = u32(Method.User_Direct), Call.e = cmethods index (>= 1); evaluate the receiver, then the arguments (converted to
         the Func type's parameters 1..), direct C call with the receiver first; Call.type = the method's return type. A wrong
         argument count sets Node_Flag.Bad_Arity (evaluate everything, then TypeError
         `C.m() takes 2 positional arguments but 3 were given` / `missing 1 required positional argument: 'x'`).
       - every other receiver (static Value, or Instance(C) with a slot / field / cattr / unknown name): Call.d =
         u32(Method.Value_Method); evaluate and box the receiver, box the arguments, `rt_val_call_method(recv, name, args, n)` with
         the name = the callee Attribute's `b`; Call.type = TY_VALUE. (The runtime follows CPython's lookup order and binds methods.)
       - A receiver whose static type is a container / str keeps the milestone-2 method table (append, keys, ...). Any other
         method name on a Value receiver is dynamic (Value_Method) when the program defines a class, except the names of methods
         of the builtin types that are not supported (sort, pop, join, ...: `unsupported method`); a missing name is the run-time
         AttributeError.
   * Attribute load `o.name` (not a call callee): Attribute.type = TY_VALUE (except type(x).__name__: str), Attribute.d / .e:
       ATTR_FIELD (d = 1): o has static type Instance(C) and `name` is classes[C].fields[e]: read the struct member (test the present
         flag first when `.flag`). ATTR_DYNAMIC (d = 2): `rt_val_getattr(box(o), name)`: Instance(C) with a name that is not a field
         (class attribute, slot, name added later, absent), or o of type Value. ATTR_CLASS_ATTR (d = 3, Attribute.c = cid, e = index
         in cattrs): `C.name` where name is a class attribute (read the cattr, present test). `C.name` for any other name is
         ATTR_DYNAMIC on the class value (`rt_val_class(&desc)`), which raises `type object 'C' has no attribute 'x'`.
       A method name used as a non-call value is a compile error (see 9: `methods cannot be used as values`).
   * Attribute store target `o.name = v`, `o.name += v` (Assign / Aug_Assign targets, also chained): Attribute.type = TY_VALUE,
     d / e as for loads: ATTR_FIELD store into the struct member (+ set the flag), ATTR_DYNAMIC `rt_val_setattr(box(o), name, box(v))`,
     ATTR_CLASS_ATTR store into cattrs[e] (+ present = 1), ATTR_CLASS_SLOT (d = 4, c = cid, e = cmethods index): `C.m = f` replaces
     the method slot: store the (boxed) function value into the slot (set = 1). The object is evaluated once (after the value of an
     Assign, before the right operand of an Aug_Assign, as in Python). The value is converted to Value.
   * `del o.name`: Del.a = list of Attribute nodes (kinds as above): ATTR_FIELD clears the present flag (the field has `.flag` for
     this), ATTR_DYNAMIC `rt_val_delattr(box(o), name)`.
   * isinstance(x, T): as in the milestone-2 section; T may also contain user classes: Call.d has ISA_CLASS set and every class Name
     inside T (a Name, or the members of a Tuple_Display) carries `.b` = class symbol, `.c` = cid + 1, type Class_Obj. The test is
     the OR of the kind bits (`rt_val_isinstance_kind`) and `rt_val_isinstance_class(v, &desc)` for each class. Call.e = 1 / 2 when
     the static type decides (x of type Instance(C): True iff C is in T; a plain builtin type: True iff its bit is in the mask).
   * type(x).__name__ with x of static type Instance(C): Attribute.c = the interned class name (a constant); with x Value the
     run-time rt_val_type_name(x) (an instance gives its class name).
   * print / str / repr of an instance (`<__main__.C object at 0x...>`), truthiness of an instance (always true), `x is None`
     (constant False for an Instance), ==, != (identity), `in` a container: all through the Value / dynamic paths (an Instance is
     boxed with rt_val_obj(&inst->hdr)); an Instance operand of arithmetic is boxed too: the result is Value and the runtime raises
     the TypeError (`unsupported operand type(s) for +: 'Thing' and 'int'`). min(a, b) / max(a, b) of two Value operands is
     accepted (result Value): the emitter lowers it with rt_val_min2 / rt_val_max2.
   * Instance -> Value conversion = box with `rt_val_obj`; Value -> Instance(C) (a declared `x: C = v`) = checked unbox
     (TypeError unless the object's class is C). An Instance joined with another type in a variable gives Value; two instances of
     the same class keep Instance(C).

5. hasattr / getattr / setattr / delattr (Builtin.Hasattr .. Delattr; the arguments are (o, name[, v|default])):
   Call.d = ATTR_FIELD / ATTR_DYNAMIC / ATTR_COMPUTED, Call.e = the field index for ATTR_FIELD. With a CONSTANT name (the second
   argument is a Str_Lit, its `a` = the interned name) they compile like `o.name` / `o.name = v` / a present test / `del o.name`
   (hasattr of an ATTR_FIELD without flag: true; with flag: the flag; ATTR_DYNAMIC: rt_val_hasattr). With a computed name
   (ATTR_COMPUTED) use rt_val_hasattr / getattr / setattr / delattr on the boxed receiver and the boxed name. getattr with a default
   (3 arguments): rt_val_getattr_default; the default is evaluated eagerly (before the lookup), as in Python. Result types: hasattr
   bool; getattr Value; setattr / delattr None. The first argument may be an Instance or a Value (a class name as first argument is
   a compile error). A non-str static type of the name argument is a compile error.

6. RUN-TIME CHANGES (item 7), decided from the whole program in the rounds:
   * `C.m = f` (receiver the class name) where `m` is a method defined by `def` in C: Class_Method.slot = true. Calls of m
     through an instance or Value are never direct (Method.Value_Method, the runtime reads the slot); direct calls of the slot
     method inside the class are dynamic too. If m is not a def'd method: class attribute (cattrs), see 1.
   * `o.name = v` outside the class's own methods (receiver static Instance(C), name not yet a field): a field of C with
     `outside` = true and a flag. A receiver of static type Value (unknown class): no field is created (rt_val_setattr stores into
     the instance's extra table or into an existing field); every class that defines a method of that name gets a slot for it and
     by_name. `del o.name`: the field gets a flag (every class that has a field of that name when the receiver is a Value).
   * A computed-name setattr / delattr: by_name on the class of the receiver (all classes if the receiver is not an Instance);
     delattr also all_flags there. Computed-name getattr / hasattr need nothing in the checker.
   * `a.show = f` / `a.show = lambda: ...` is an ordinary outside field `show`; a call `a.show()` is a Value_Method call: the
     runtime finds the field value (a function stored on the instance is NOT bound) and calls it with the arguments given.
   * `globals()`: only legal as the object of a Subscript: `globals()[key]` (load or store target; not `del`, not augmented).
     Subscript.c = GLOBALS_ACCESS (1), Subscript.d = the interned constant key (0 when the key is not a Str_Lit), Subscript.e = the
     module-level Global / Func symbol of that name (0 when unknown or not constant); the object node (the Call of Builtin.Globals)
     is never emitted, the key must be of type str or Value, Subscript.type = TY_VALUE. Load: rt_globals_get(key) (NameError text of
     the runtime); store: rt_globals_set(key, box(v)). Symbol.glob of every module-level Global / Func symbol says which of
     GLOB_READ / GLOB_WRITE can address it (constant key: that name only; computed key: every module-level name): the emitter
     registers each symbol with glob != 0 in rt_globals at module start with the address of its rt_val slot. A Global variable that
     a store can replace is forced to type Value (its ordinary stores box); a DECLARED (annotated) module variable cannot be
     replaced through globals() with a computed key (compile error). Functions replaced through globals(): the specialisation part
     (ck_slot_forced / ck_slot_forced_all, set here) makes them slots.

7. EXECUTION ORDER. A class must be defined (its statement executed) before it is used: a use at module level before the Class_Def
   statement is a compile error; a function / method that mentions a class is checked like a function that reads a module variable
   (a module-level call of it is accepted only when the class statement came earlier). Constructor and direct method calls count as
   calls of __init__ / the method for the execution-order rule; a dynamic method call counts as a call of every method of that name.

8. NOT EXACT (known gaps, accepted): storing a Value into a declared int / str slot aborts (P3); reading an attribute that nothing
   in the program ever assigns is a run-time AttributeError exactly as in CPython; `globals()[name]` of a class name or of a name
   that does not exist raises the runtime's error (CPython: KeyError for a missing name).

9. NEW COMPILE-ERROR MESSAGES (substrings): `inheritance is not supported` (parser), `special method '__x__' is not supported`,
   `class-body assignments are not supported`, `class bodies may only contain methods, pass and docstrings`, `methods must take a
   receiver parameter`, `method 'm' is defined twice in class 'C'`, `'x' is both a method and a field of class 'C'`,
   `the class 'C' cannot be used as a value`, `'__init__' must not return a value`, `methods cannot be used as values`, `dunder
   attributes are not supported`, `class 'C' is already defined`, `cannot assign to 'C': it is already defined as a class`,
   `the first argument of getattr/hasattr/setattr/delattr cannot be a class`, `globals() is only supported as globals()[name]`.
*/

// Persistent analysis state of the class part (grows monotonically over the rounds; a change sets ck_changed).
ck_class_ids:        map[u32]int // class name -> class id
ck_cls_outside:      map[u64]bool // (class id, name): a field that code outside the class's methods assigns
ck_cls_cattr:        map[u64]bool // (class id, name): a class attribute
ck_cls_deleted:      map[u64]bool // (class id, name): the field may be deleted
ck_cls_slot:         map[u64]bool // (class id, name): the method is assigned through its class
ck_cls_by_name:      map[int]bool // class id -> computed-name set / delete can reach it
ck_cls_all_flags:    map[int]bool // class id -> a delete through a computed name can reach it
ck_attr_names:       map[u32]bool // every attribute name that is assigned anywhere (fields, class attributes)
ck_glob_read_names:  map[u32]bool // module-level names that a constant-key globals()[...] read addresses
ck_glob_write_names: map[u32]bool // module-level names that a constant-key globals()[...] store addresses
ck_glob_read_any:    bool // a computed-key read exists
ck_glob_write_any:   bool // a computed-key store exists
ck_glob_read_any_lib:  bool // a computed-key read exists in a Lib or third-party module (does not reach user globals)
ck_glob_write_any_lib: bool // a computed-key store exists in a Lib or third-party module (does not reach user globals)
ck_eval_globals:     bool // reachable eval()/exec() may read/write module globals
ck_eval_used:        bool // program calls or references eval()/exec() (can create dynamic classes/attrs)
ck_eval_func_indices: map[int]bool // ck_funcs indices containing default-globals eval()/exec()

ck_mark_eval_globals :: proc() {
	if ck_cur_func == 0 {
		if !ck_eval_globals {
			ck_eval_globals = true
			ck_changed = true
		}
	} else {
		ck_eval_func_indices[ck_cur_fi] = true
	}
}
// ---------------------------------------------------------------------------
// Classes (milestone 2, item 2): the class table, the methods and the fields. See the block 'Checker output contract: classes'.
// ---------------------------------------------------------------------------

ck_init_name:    u32 // interned "__init__"
ck_meth_ret:     map[u32]Type_Id // method Func_Def node -> the join of its inferred return type so far; survives the rounds
ck_outside_list: [dynamic][2]u32 // (class id, name) of the fields that only outside code assigns, in the order they were found
ck_cattr_list:   [dynamic][2]u32 // (class id, name) of the class attributes, in the order they were found

ck_ckey :: proc(cid: int, name: u32) -> u64 {
	return u64(cid) << 32 | u64(name)
}

// Called once by ck_init before the type mark: the class ids and the Instance / Class_Obj types, which keep their ids over the rounds.
ck_class_prepare :: proc() {
	ck_class_ids = make(map[u32]int)
	ck_cls_outside = make(map[u64]bool)
	ck_cls_cattr = make(map[u64]bool)
	ck_cls_deleted = make(map[u64]bool)
	ck_cls_slot = make(map[u64]bool)
	ck_cls_by_name = make(map[int]bool)
	ck_cls_all_flags = make(map[int]bool)
	ck_attr_names = make(map[u32]bool)
	native_register_attr_names()
	ck_glob_read_names = make(map[u32]bool)
	ck_glob_write_names = make(map[u32]bool)
	ck_glob_read_any = false
	ck_glob_write_any = false
	ck_glob_read_any_lib = false
	ck_glob_write_any_lib = false
	ck_eval_globals = false
	ck_eval_used = false
	ck_eval_func_indices = make(map[int]bool)
	ck_meth_ret = make(map[u32]Type_Id)
	ck_init_name = intern("__init__")
	clear(&classes)
	for stmt in list_get(nodes[module_root].a) {
		nd := nodes[stmt]
		if nd.kind != .Class_Def {
			continue
		}
		if _, known := ck_class_ids[nd.a]; known {
			fatal(nd.pos, "class '%s' is already defined: redefinition is not supported", intern_get(nd.a))
		}
		cid := len(classes)
		ck_class_ids[nd.a] = cid
		inst_type := Type_Id(len(types))
		append(&types, Type{.Instance, u32(cid), 0})
		cls_type := Type_Id(len(types))
		append(&types, Type{.Class_Obj, u32(cid), 0})
		disp := nd.a
		if dn, known := ld_display_names[nd.a]; known {
			disp = dn
		}
		append(&classes, Class_Info{name = nd.a, display_name = disp, node = stmt, inst_type = inst_type, cls_type = cls_type})
		nodes[stmt].c = u32(cid)
		nodes[stmt].type = cls_type
	}
	ck_class_hierarchy()
}

ck_methods_by_name: map[u32][dynamic]u32 // method name -> indices into cmethods (rebuilt each round)

// Start of a round: the class symbols (before the functions are collected: their annotations may name classes) and empty tables.
ck_collect_class_syms :: proc() {
	clear(&cmethods)
	append(&cmethods, Class_Method{})
	for _, &list in ck_methods_by_name {
		clear(&list)
	}
	ck_ensure_base_bindings()
	for i in 0 ..< len(classes) {
		cls := &classes[i]
		nd := nodes[cls.node]
		ck_check_reserved(nd.a, nd.pos, "define class")
		if ck_base_defs[nd.a] != 0 {
			fatal(nd.pos, "class '%s' is already defined as a function: a name can only be bound once", intern_get(nd.a))
		}
		cls.sym = sym_add(Symbol{name = nd.a, kind = .Class, type = cls.cls_type, node = cls.node})
		ck_glob_set(nd.a, cls.sym)
		nodes[cls.node].d = cls.sym
		clear(&cls.fields)
		clear(&cls.cattrs)
		clear(&cls.methods)
		cls.init = 0
		cls.by_name = ck_cls_by_name[i]
		cls.all_flags = ck_cls_all_flags[i]
	}
}

ck_is_dunder :: proc(name: u32) -> bool {
	text := intern_get(name)
	return len(text) > 4 && text[:2] == "__" && text[len(text) - 2:] == "__"
}

// After the functions are collected: the methods and the fields of every class.
ck_collect_classes :: proc() {
	for cid in 0 ..< len(classes) {
		ck_collect_class(cid)
	}
}

ck_collect_class :: proc(cid: int) {
	for stmt in list_get(nodes[classes[cid].node].b) {
		nd := nodes[stmt]
		#partial switch nd.kind {
		case .Pass:
		case .Expr_Stmt:
			if nodes[nd.a].kind != .Str_Lit && !(nodes[nd.a].kind == .Name && nodes[nd.a].a == intern("Ellipsis")) {
				fatal(nd.pos, "class bodies may only contain methods, pass and docstrings: this expression statement is not supported")
			}
		case .Func_Def:
			ck_collect_method(cid, stmt)
		case .Ann_Assign:
			if nd.c != 0 {
				fatal(nd.pos, "class-body assignments are not supported (this includes __slots__): assign a class attribute after the class, as 'C.name = value'")
			}
			tn := nodes[nd.a]
			if tn.kind == .Name {
				ck_check_reserved(tn.a, tn.pos, "annotate")
				if ck_is_dunder(tn.a) {
					fatal(nd.pos, "dunder attributes are not supported: '%s'", intern_get(tn.a))
				}
			}
			ck_annotation(nd.b)
		case .Assign, .Aug_Assign:
			fatal(nd.pos, "class-body assignments are not supported (this includes __slots__): assign a class attribute after the class, as 'C.name = value'")
		case .Class_Def:
			fatal(nd.pos, "nested classes are not supported")
		case:
			fatal(nd.pos, "class bodies may only contain methods, pass and docstrings")
		}
	}
	ck_class_fields(cid)
}

// One method: its symbol, its Func type (receiver first) and its entry in ck_funcs (checked with the functions).
ck_collect_method :: proc(cid: int, stmt: u32) {
	cls := &classes[cid]
	nd := nodes[stmt]
	mname := intern_get(nd.a)
	is_init := nd.a == ck_init_name
	if !is_init && ck_is_dunder(nd.a) && !ck_is_special(nd.a) && !ld_pos_is_lib_or_tp(nd.pos) {
		fatal(nd.pos, "special method '%s' is not supported", mname)
	}
	for existing in cls.methods {
		if cmethods[existing].name == nd.a {
			fatal(nd.pos, "method '%s' is defined twice in class '%s'", mname, intern_get(cls.name))
		}
	}
	params := list_get(nd.b)
	count := len(params) / 3
	if count == 0 {
		fatal(nd.pos, "methods must take a receiver parameter: write def %s(self, ...)", mname)
	}
	if param_kwonly(params[1]) {
		fatal(nd.pos, "methods must take a receiver parameter: write def %s(self, ...)", mname)
	}
	ck_check_params(stmt)
	ptypes := make([dynamic]Type_Id, 0, count, context.temp_allocator)
	pallowed := make([dynamic]u32, 0, count)
	forced_param := false
	for i in 0 ..< count {
		pname := params[3 * i]
		annotation, default_value := param_split(params[3 * i + 1])
		if i == 0 {
			if default_value != 0 {
				fatal(nd.pos, "methods must take a receiver parameter: the first parameter of '%s' cannot have a default value", mname)
			}
			if annotation != 0 && ck_annotation(annotation) != cls.inst_type {
				fatal(nd.pos, "the receiver of method '%s' can only be annotated with its own class '%s'", mname, intern_get(cls.name))
			}
			append(&ptypes, cls.inst_type)
			append(&pallowed, 0)
			continue
		}
		if annotation != 0 {
			declared := ck_annotation(annotation)
			pkey := ck_key(stmt, pname)
			if ck_value_params[pkey] {
				append(&ptypes, TY_VALUE)
				append(&pallowed, 0)
				forced_param = true
			} else {
				append(&ptypes, ck_slot_type(declared, pkey))
				append(&pallowed, ck_allowed(declared))
			}
		} else {
			append(&ptypes, TY_VALUE)
			append(&pallowed, 0)
		}
	}
	ret := TY_NONE
	ret_allowed: u32
	inferred := false
	if !is_init {
		if nd.d != 0 {
			declared := ck_annotation(nd.d)
			ret_allowed = ck_allowed(declared)
			ret = ck_slot_type(declared, ck_key(stmt, 0))
			if ck_value_rets[ck_key(stmt, 0)] {
				ret = TY_VALUE
				ret_allowed = 0
			} else if forced_param && declared != TY_NONE && declared != TY_VALUE {
				ret = TY_VALUE
				ret_allowed = 0
			}
		} else {
			ret = ck_meth_ret[stmt]
			inferred = true
		}
	}
	ftype := type_func(ret, ptypes[:])
	sym := sym_add(Symbol{name = nd.a, kind = .Method, type = ftype, node = stmt})
	nodes[stmt].e = sym
	nodes[stmt].type = ftype
	mi := u32(len(cmethods))
	append(&cmethods, Class_Method {
		name      = nd.a,
		cls       = u32(cid),
		node      = stmt,
		sym       = sym,
		slot      = ck_cls_slot[ck_ckey(cid, nd.a)],
		is_init   = is_init,
		live      = true,
		needs_slot = true,
	})
	mlist := &ck_methods_by_name[nd.a]
	if mlist == nil {
		ck_methods_by_name[nd.a] = make([dynamic]u32, 0, 2)
		mlist = &ck_methods_by_name[nd.a]
	}
	append(mlist, mi)
	append(&cls.methods, mi)
	if is_init {
		cls.init = mi
	}
	ck_func_of[sym] = len(ck_funcs)
	append(&ck_funcs, Ck_Func{node = stmt, sym = sym, pallowed = pallowed, ret_allowed = ret_allowed, inst = -1, inferred = inferred, method = mi, top_order = ck_order_pos(nodes[classes[cid].node].pos)})
}

// A method whose return type is inferred and that never returns normally returns None.
ck_class_resolve_rets :: proc() -> bool {
	changed := false
	for i in 1 ..< len(cmethods) {
		node := cmethods[i].node
		if nodes[node].d == 0 && !cmethods[i].is_init && ck_meth_ret[node] == TY_INVALID {
			ck_meth_ret[node] = TY_NONE
			changed = true
		}
	}
	return changed
}

// The return slot of an inferred method takes the type of a returned value.
ck_method_ret_note :: proc(fn: Ck_Func, vt: Type_Id) {
	have := ck_meth_ret[fn.node]
	joined := ck_vjoin(have, vt)
	if joined != have {
		ck_meth_ret[fn.node] = joined
		types[symbols[fn.sym].type].a = joined
		ck_cur_ret = joined
		ck_changed = true
	}
}

// Does the subtree mention the name `name` (a Name node), or, with `ret`, contain a `return`?
ck_mentions :: proc(n: u32, name: u32, ret: bool) -> bool {
	if n == 0 {
		return false
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Name:
		return nd.a == name
	case .Return:
		return ret || ck_mentions(nd.a, name, ret)
	case .Unary, .Attribute, .Expr_Stmt:
		return ck_mentions(nd.a, name, ret)
	case .Binary, .Bool_Op, .Subscript, .Aug_Assign, .Assert, .Walrus:
		return ck_mentions(nd.a, name, ret) || ck_mentions(nd.b, name, ret)
	case .If_Exp, .Slice:
		return ck_mentions(nd.a, name, ret) || ck_mentions(nd.b, name, ret) || ck_mentions(nd.c, name, ret)
	case .Ann_Assign:
		return ck_mentions(nd.a, name, ret) || ck_mentions(nd.c, name, ret)
	case .Lambda:
		return ck_mentions(nd.b, name, ret)
	case .Compare:
		if ck_mentions(nd.a, name, ret) {
			return true
		}
		ops := list_get(nd.b)
		for i := 1; i < len(ops); i += 2 {
			if ck_mentions(ops[i], name, ret) {
				return true
			}
		}
	case .Call:
		if ck_mentions(nd.a, name, ret) || ck_mentions_list(nd.b, name, ret) {
			return true
		}
		keywords := list_get(nd.c)
		for i := 1; i < len(keywords); i += 2 {
			if ck_mentions(keywords[i], name, ret) {
				return true
			}
		}
	case .List_Display, .Tuple_Display, .Dict_Display:
		return ck_mentions_list(nd.a, name, ret)
	case .Del:
		return ck_mentions_list(nd.a, name, ret)
	case .Assign:
		return ck_mentions(nd.a, name, ret) || ck_mentions(nd.b, name, ret) || ck_mentions_list(nd.c, name, ret)
	case .If:
		return ck_mentions(nd.a, name, ret) || ck_mentions_list(nd.b, name, ret) || ck_mentions_list(nd.c, name, ret)
	case .While:
		return ck_mentions(nd.a, name, ret) || ck_mentions_list(nd.b, name, ret)
	case .For:
		return ck_mentions(nd.a, name, ret) || ck_mentions(nd.b, name, ret) || ck_mentions_list(nd.c, name, ret)
	case .Raise:
		return ck_mentions(nd.a, name, ret) || ck_mentions(nd.b, name, ret)
	case .Try:
		for blk in ck_try_blocks(nd) {
			if ck_mentions_list(blk, name, ret) {
				return true
			}
		}
		for h in list_get(nd.b) {
			if ck_mentions(nodes[h].a, name, ret) {
				return true
			}
		}
	case .List_Comp, .Gen_Exp:
		if ck_mentions(nd.a, name, ret) {
			return true
		}
		for clause in list_get(nd.b) {
			cn := nodes[clause]
			if ck_mentions(cn.a, name, ret) || ck_mentions(cn.b, name, ret) || ck_mentions_list(cn.c, name, ret) {
				return true
			}
		}
	}
	return false
}

ck_mentions_list :: proc(ref: u32, name: u32, ret: bool) -> bool {
	for item in list_get(ref) {
		if ck_mentions(item, name, ret) {
			return true
		}
	}
	return false
}

// Is `n` the attribute `recv.<name>` of the receiver name `recv`?
ck_is_recv_attr :: proc(n: u32, recv: u32) -> bool {
	nd := nodes[n]
	return nd.kind == .Attribute && nodes[nd.a].kind == .Name && nodes[nd.a].a == recv
}

// The fields of a class: the names assigned through the receiver in any method (__init__ first), then those that outside code
// assigns, then the flags (contract 3).
ck_class_fields :: proc(cid: int) {
	cls := &classes[cid]
	if cls.dyn {
		// a hierarchy class keeps all its instance attributes in the instance's attribute table: no struct fields
		if cls.init != 0 {
			ck_scan_method_fields(cid, cls.init)
		}
		for mi in cls.methods {
			if mi != cls.init {
				ck_scan_method_fields(cid, mi)
			}
		}
		for entry in ck_cattr_list {
			if int(entry[0]) == cid {
				append(&cls.cattrs, Class_Attr{name = entry[1]})
			}
		}
		return
	}
	if cls.init != 0 {
		ck_scan_method_fields(cid, cls.init)
	}
	for mi in cls.methods {
		if mi != cls.init {
			ck_scan_method_fields(cid, mi)
		}
	}
	inside := len(cls.fields)
	for entry in ck_outside_list {
		if int(entry[0]) == cid {
			ck_add_field(cid, entry[1])
		}
	}
	clean := ck_flag_free(cid)
	for i in 0 ..< len(cls.fields) {
		f := &cls.fields[i]
		f.outside = i >= inside
		f.flag = f.outside || !clean[f.name] || ck_cls_deleted[ck_ckey(cid, f.name)] || cls.all_flags
	}
	for entry in ck_cattr_list {
		if int(entry[0]) == cid {
			append(&cls.cattrs, Class_Attr{name = entry[1]})
		}
	}
}

ck_scan_method_fields :: proc(cid: int, mi: u32) {
	node := nodes[cmethods[mi].node]
	ck_scan_fields(cid, node.c, list_get(node.b)[0])
}

ck_add_field :: proc(cid: int, name: u32) {
	cls := &classes[cid]
	if ck_is_dunder(name) {
		if ld_pos_is_lib_or_tp(nodes[cls.node].pos) {
			return
		}
		fatal(nodes[cls.node].pos, "dunder attributes are not supported: '%s'", intern_get(name))
	}
	ck_attr_names[name] = true
	if cls.dyn {
		return
	}
	for f in cls.fields {
		if f.name == name {
			return
		}
	}
	for mi in cls.methods {
		if cmethods[mi].name == name {
			fatal(nodes[cls.node].pos, "'%s' is both a method and a field of class '%s'", intern_get(name), intern_get(cls.name))
		}
	}
	append(&cls.fields, Class_Field{name = name})
}

ck_field_target :: proc(cid: int, target: u32, recv: u32) {
	if ck_is_recv_attr(target, recv) {
		ck_add_field(cid, nodes[target].b)
	}
}

// The names assigned as `recv.x = v` (or by setattr(recv, 'x', v)) in a statement list, at any depth.
ck_scan_fields :: proc(cid: int, ref: u32, recv: u32) {
	for stmt in list_get(ref) {
		nd := nodes[stmt]
		#partial switch nd.kind {
		case .Assign:
			ck_field_target(cid, nd.a, recv)
			for extra_target in list_get(nd.c) {
				ck_field_target(cid, extra_target, recv)
			}
		case .Ann_Assign:
			ck_field_target(cid, nd.a, recv)
		case .If:
			ck_scan_fields(cid, nd.b, recv)
			ck_scan_fields(cid, nd.c, recv)
		case .While:
			ck_scan_fields(cid, nd.b, recv)
		case .For:
			ck_scan_fields(cid, nd.c, recv)
		case .Try:
			for blk in ck_try_blocks(nd) {
				ck_scan_fields(cid, blk, recv)
			}
		case .Expr_Stmt:
			call := nodes[nd.a]
			if call.kind == .Call && nodes[call.a].kind == .Name && intern_get(nodes[call.a].a) == "setattr" {
				args := list_get(call.b)
				if len(args) >= 2 && nodes[args[0]].kind == .Name && nodes[args[0]].a == recv && nodes[args[1]].kind == .Str_Lit {
					ck_add_field(cid, nodes[args[1]].a)
				}
			}
		}
	}
}

// The fields that are present from the end of the constructor on (contract 3): no flag needed unless something deletes them.
ck_flag_free :: proc(cid: int) -> map[u32]bool {
	clean := make(map[u32]bool, 8, context.temp_allocator)
	init := classes[cid].init
	if init == 0 {
		return clean
	}
	fnode := nodes[cmethods[init].node]
	recv := list_get(fnode.b)[0]
	for stmt in list_get(fnode.c) {
		nd := nodes[stmt]
		if nd.kind == .Assign && nd.c == 0 && ck_is_recv_attr(nd.a, recv) {
			if ck_mentions(nd.b, recv, false) {
				break
			}
			clean[nodes[nd.a].b] = true
			continue
		}
		if ck_mentions(stmt, recv, true) {
			break
		}
	}
	return clean
}

// The `class` statement: the class exists from here on (the methods are checked with the functions).
ck_class_def :: proc(s: u32) {
	nd := nodes[s]
	if ck_cur_func != 0 || ck_depth != 0 {
		fatal(nd.pos, "classes are only supported at the top level of the module")
	}
	sym := classes[nd.c].sym
	ck_flow_set(&ck_flow, sym)
	ck_bound[sym] = true
}
// ---- class references, constructors, method calls and attribute access ----

Ck_Attr_Mode :: enum {
	Load,
	Store,
	Del,
}

ck_find_field :: proc(cid: int, name: u32) -> int {
	for f, i in classes[cid].fields {
		if f.name == name {
			return i
		}
	}
	return -1
}

ck_find_cattr :: proc(cid: int, name: u32) -> int {
	for c, i in classes[cid].cattrs {
		if c.name == name {
			return i
		}
	}
	return -1
}

// The cmethods index of the method `name` of class `cid` (defined by `def`), 0 when there is none.
ck_find_method :: proc(cid: int, name: u32) -> u32 {
	for mi in classes[cid].methods {
		if cmethods[mi].name == name {
			return mi
		}
	}
	return 0
}

// Persistent marks: each new mark makes another round run.
ck_mark_outside :: proc(cid: int, name: u32) {
	key := ck_ckey(cid, name)
	if !ck_cls_outside[key] {
		ck_cls_outside[key] = true
		append(&ck_outside_list, [2]u32{u32(cid), name})
		ck_attr_names[name] = true
		ck_changed = true
	}
}

ck_mark_cattr :: proc(cid: int, name: u32) {
	key := ck_ckey(cid, name)
	if !ck_cls_cattr[key] {
		ck_cls_cattr[key] = true
		append(&ck_cattr_list, [2]u32{u32(cid), name})
		ck_attr_names[name] = true
		ck_changed = true
	}
}

ck_mark_slot :: proc(cid: int, name: u32) {
	key := ck_ckey(cid, name)
	if !ck_cls_slot[key] {
		ck_cls_slot[key] = true
		ck_changed = true
	}
}

ck_mark_deleted :: proc(cid: int, name: u32) {
	key := ck_ckey(cid, name)
	if !ck_cls_deleted[key] {
		ck_cls_deleted[key] = true
		ck_changed = true
	}
}

ck_mark_by_name :: proc(cid: int) {
	if !ck_cls_by_name[cid] {
		ck_cls_by_name[cid] = true
		ck_changed = true
	}
}

// Every attribute name that some statement assigns (`x.name = v`, setattr with a constant name) or some class defines as a method.
ck_prescan_attrs :: proc(ref: u32) {
	for stmt in list_get(ref) {
		nd := nodes[stmt]
		#partial switch nd.kind {
		case .Func_Def:
			ck_prescan_attrs(nd.c)
		case .Class_Def:
			for member in list_get(nd.b) {
				if nodes[member].kind == .Func_Def {
					ck_attr_names[nodes[member].a] = true
					ck_prescan_attrs(nodes[member].c)
				}
			}
		case .Assign:
			ck_prescan_target(nd.a)
			for extra_target in list_get(nd.c) {
				ck_prescan_target(extra_target)
			}
		case .Ann_Assign, .Aug_Assign:
			ck_prescan_target(nd.a)
		case .If:
			ck_prescan_attrs(nd.b)
			ck_prescan_attrs(nd.c)
		case .While:
			ck_prescan_attrs(nd.b)
		case .For:
			ck_prescan_attrs(nd.c)
		case .Try:
			for blk in ck_try_blocks(nd) {
				ck_prescan_attrs(blk)
			}
		case .Expr_Stmt:
			call := nodes[nd.a]
			if call.kind == .Call && nodes[call.a].kind == .Name && intern_get(nodes[call.a].a) == "setattr" {
				args := list_get(call.b)
				if len(args) >= 2 && nodes[args[1]].kind == .Str_Lit {
					ck_attr_names[nodes[args[1]].a] = true
				}
			}
		}
	}
}

ck_prescan_target :: proc(target: u32) {
	if nodes[target].kind == .Attribute {
		ck_attr_names[nodes[target].b] = true
	}
}
// Method names of the builtin types that this compiler does not support: calling one on a receiver of unknown type stays a compile error.
CK_PY_METHOD_NAMES := [?]string {
	"sort", "reverse", "pop", "extend", "insert", "remove", "index", "count", "clear", "copy", "get", "update", "setdefault",
	"popitem", "join", "split", "strip", "lstrip", "rstrip", "replace", "startswith", "endswith", "find", "rfind",
	"isdigit", "isalpha", "title", "capitalize", "add", "discard", "union", "intersection", "difference", "encode", "decode",
	"fromkeys", "isupper", "islower", "isspace", "zfill", "center", "ljust", "rjust", "splitlines", "partition", "swapcase",
	"as_integer_ratio", "bit_count", "bit_length", "casefold", "denominator", "expandtabs", "format_map", "from_bytes",
	"from_number", "fromhex", "hex", "is_integer", "isalnum", "isascii", "isdecimal", "isidentifier", "isnumeric",
	"isprintable", "istitle", "maketrans", "numerator", "removeprefix", "removesuffix", "rindex", "rpartition", "rsplit",
	"to_bytes", "translate",
	"isdisjoint", "mapping",
}
// `C.__module__ = 'x'` (abc.py: `ABCMeta.__module__ = 'abc'`, where ABCMeta is a class held in a variable), `f.__isabstractmethod__ = True`
// (abc.py's abstractmethod: f is a function value) and `cls.__abstractmethods__ = frozenset(...)` (abc.update_abstractmethods) are stores like
// any other; on an instance of a class of the program ck_add_field still refuses them.
ck_dunder_class_store_ok :: proc(target: u32) -> bool {
	tn := nodes[target]
	if tn.kind != .Attribute {
		return false
	}
	if ld_pos_is_lib_or_tp(tn.pos) {
		return true
	}
	name := intern_get(tn.b)
	return name == "__module__" || name == "__isabstractmethod__" || name == "__abstractmethods__" || name == "__doc__" || name == "__objclass__" || name == "__traceback__" || name == "__annotate__" || name == "__annotations__"
}

// A statement of the program may reach a dunder store target before the value is evaluated.
ck_check_dunder_targets :: proc(nd: Node) {
	if nodes[nd.a].kind == .Attribute && ck_is_dunder(nodes[nd.a].b) && !ck_dunder_class_store_ok(nd.a) && !ld_pos_is_lib_or_tp(nodes[nd.a].pos) {
		fatal(nodes[nd.a].pos, "dunder attributes are not supported: '.%s'", intern_get(nodes[nd.a].b))
	}
	for extra_target in list_get(nd.c) {
		if nodes[extra_target].kind == .Attribute && ck_is_dunder(nodes[extra_target].b) && !ld_pos_is_lib_or_tp(nodes[extra_target].pos) {
			fatal(nodes[extra_target].pos, "dunder attributes are not supported: '.%s'", intern_get(nodes[extra_target].b))
		}
	}
}
// An attribute name of a builtin type that this compiler does not support and that no code of the program assigns: reading it through a
// receiver of unknown type would be an AttributeError at run time, where CPython finds it on an int, str, list, ... (`v[0].real`).
ck_py_only_name :: proc(name: u32) -> bool {
	if ck_attr_names[name] {
		return false
	}
	text := intern_get(name)
	for known in CK_PY_METHOD_NAMES {
		if known == text {
			return true
		}
	}
	return false
}

// Names that a builtin value has in CPython and that the runtime does not implement (rt_meth.inc implements the others, exactly): a
// call or read of one of them through a value of unknown type is a compile error even when a class of the program has the same name,
// because the value may be a str, float, dict view, ... that has it. (Sets and bytes do not exist here, so their names are not listed.)
CK_UNIMPL_NAMES := [?]string {
	"format_map",
	"from_number", "fromhex", "hex",
	"isdisjoint", "mapping",
}

ck_unimpl_text :: proc(text: string) -> bool {
	for known in CK_UNIMPL_NAMES {
		if known == text {
			return true
		}
	}
	return false
}

ck_unimpl_name :: proc(name: u32) -> bool {
	return ck_unimpl_text(intern_get(name))
}

// Can the program have an object with an attribute of this name (a method of a class or an assigned attribute)?
ck_is_user_name :: proc(name: u32) -> bool {
	if ck_attr_names[name] {
		return true
	}
	if len(classes) == 0 && !p_rtc_made && !ck_eval_used && !ld_has_dyn_attr_mods && !pybridge_used {
		return false
	}
	text := intern_get(name)
	for known in CK_PY_METHOD_NAMES {
		if known == text {
			return false
		}
	}
	return true
}

// The class a Name node refers to (and its symbol), -1 when the node is not a class name.
ck_name_class :: proc(n: u32) -> (cid: int, sym: u32) {
	nd := nodes[n]
	if nd.kind != .Name {
		return -1, 0
	}
	found, ok := ck_lookup_opt(nd.a, ld_pos_is_lib_or_tp(nd.pos), nd.pos)
	if !ok {
		if ld_pos_is_lib_or_tp(nd.pos) {
			return -1, 0
		}
		found = ck_lookup(nd.a, nd.pos)
	}
	if symbols[found].kind != .Class {
		return -1, 0
	}
	return int(nodes[symbols[found].node].c), found
}

// The Name node `n` is a use of the class symbol `sym` (the callee of a constructor call, the object of an attribute): it
// is not evaluated, and the class must have been defined when this runs.
ck_class_ref :: proc(n: u32, sym: u32) {
	nd := nodes[n]
	cid := int(nodes[symbols[sym].node].c)
	nodes[n].b = sym
	nodes[n].c = u32(cid + 1)
	nodes[n].type = classes[cid].cls_type
	nodes[n].flags -= {.Maybe_Unbound}
	if ck_cur_func != 0 {
		ck_note_read(sym)
	} else if !ck_flow.dead && !ck_bits_has(ck_flow.must[:], sym) {
		fatal(nd.pos, "class '%s' is used before its definition has executed", intern_get(nd.a))
	}
}

// A call of the method `callee` made here: the execution-order rule treats it like a call of a function.
ck_note_callee :: proc(callee: u32, pos: u32) {
	if ck_cur_func != 0 {
		calls := &ck_funcs[ck_cur_fi].calls
		for c in calls^ {
			if c == callee {
				return
			}
		}
		append(calls, callee)
	} else if !ck_flow.dead {
		ck_record_site(pos, callee, false)
	}
}

ck_force_method_name_params_value :: proc(name: u32) {
	for mi in 1 ..< len(cmethods) {
		if cmethods[mi].name != name {
			continue
		}
		m := cmethods[mi]
		params := list_get(nodes[m.node].b)
		ptypes := list_get(types[symbols[m.sym].type].b)
		for pi in 1 ..< len(ptypes) {
			annotation, _ := param_split(params[3 * pi + 1])
			if annotation != 0 {
				pkey := ck_key(m.node, params[3 * pi])
				if !ck_value_params[pkey] {
					ck_value_params[pkey] = true
					ck_changed = true
				}
				ptypes[pi] = TY_VALUE
			}
		}
	}
}

ck_dynamic_args_maybe_force :: proc(nd: Node, name: u32) {
	force := false
	for arg in list_get(nd.b) {
		if w_plan_arg_width[nodes[arg].pos] {
			force = true
		}
	}
	kws := list_get(nd.c)
	for i := 1; i < len(kws); i += 2 {
		if w_plan_arg_width[nodes[kws[i]].pos] {
			force = true
		}
	}
	if force {
		ck_force_method_name_params_value(name)
	}
}

// A call that is resolved by name at run time: it may run any method of that name, or any function stored in an attribute.
ck_note_dynamic :: proc(name: u32, pos: u32) {
	if mlist, ok := ck_methods_by_name[name]; ok {
		for m_idx in mlist {
			mi := int(m_idx)
			if ck_cur_func != 0 {
				// no instance of a class exists before its class statement has run, so a call by name made earlier cannot run its methods
				msym := cmethods[mi].sym
				if int(msym) >= len(ck_named_stamp) {
					resize(&ck_named_stamp, max(int(msym) + 1, len(symbols) + 64))
				}
				if ck_named_stamp[msym] != ck_named_gen {
					ck_named_stamp[msym] = ck_named_gen
					append(&ck_funcs[ck_cur_fi].named, msym)
				}
			} else if ck_order_pos(nodes[classes[cmethods[mi].cls].node].pos) <= ck_order_pos(ck_top_pos) {
				ck_note_callee(cmethods[mi].sym, pos)
			}
			ck_open_method(mi)
		}
	}
	if ck_cur_func != 0 {
		ck_funcs[ck_cur_fi].dyn_calls = true
	} else if !ck_flow.dead {
		ck_record_site(pos, 0, true)
	}
}

ck_method_args :: proc(n: u32, mi: u32) {
	m := cmethods[mi]
	nd := nodes[n]
	nodes[n].flags -= {.Bad_Arity}
	nodes[n].f = 0
	arg_types, _ := ck_eval_call_args(nd)
	params := list_get(nodes[m.node].b)
	label := fmt.tprintf("%s.%s", intern_get(classes[m.cls].display_name), intern_get(m.name))
	bind := ck_bind(nd, params, 1, label)
	if bind.err != "" {
		nodes[n].flags += {.Bad_Arity}
		nodes[n].f = intern(bind.err)
		ck_note_callee(m.sym, nd.pos)
		return
	}
	ck_bind_defaults(n, &bind, params, &arg_types)
	callee_fn := ck_funcs[ck_func_of[m.sym]]
	ptypes := list_get(types[symbols[m.sym].type].b)
	for pi in 1 ..< len(ptypes) {
		annotation, _ := param_split(params[3 * pi + 1])
		if annotation == 0 {
			continue
		}
		arg := bind.slot[pi]
		if arg == 0 {
			continue
		}
		at := arg_types[arg]
		pkey := ck_key(m.node, params[3 * pi])
		if ck_value_params[pkey] {
			ptypes[pi] = u32(TY_VALUE)
			continue
		}
		// Only consult the warning pass's widening plan when the argument is a dynamic Value;
		// when the checker already knows a concrete type, ck_slot_store decides directly.
		mismatch := at == TY_VALUE && (w_plan_arg_width[nodes[arg].pos] || bind.dflt[pi])
		if !mismatch {
			fits, _ := ck_slot_store(Type_Id(ptypes[pi]), at, callee_fn.pallowed[pi])
			if !fits {
				mismatch = true
			}
		}
		if mismatch {
			ck_value_params[pkey] = true
			ptypes[pi] = u32(TY_VALUE)
			ck_funcs[ck_func_of[m.sym]].pallowed[pi] = 0
			ck_changed = true
			continue
		}
		stored, grow := ck_slot_store(Type_Id(ptypes[pi]), at, callee_fn.pallowed[pi])
		if !stored {
			ck_value_params[pkey] = true
			ptypes[pi] = u32(TY_VALUE)
			ck_funcs[ck_func_of[m.sym]].pallowed[pi] = 0
			ck_changed = true
			continue
		}
		if grow != 0 {
			ck_slot_masks[ck_key(m.node, params[3 * pi])] = grow
			ptypes[pi] = type_num(grow)
			ck_changed = true
		}
	}
	nodes[n].f = ck_plan(nd, bind)
	ck_note_callee(m.sym, nd.pos)
}

ck_construct :: proc(n: u32, sym: u32) -> Type_Id {
	nd := nodes[n]
	ck_class_ref(nd.a, sym)
	cid := int(nodes[symbols[sym].node].c)
	cls := classes[cid]
	nodes[n].builtin = .None
	if cls.dyn {
		return ck_construct_dyn(n, cid)
	}
	nodes[n].d = u32(Method.Construct)
	nodes[n].e = u32(cid)
	if cls.init == 0 {
		nodes[n].flags -= {.Bad_Arity}
		nodes[n].f = 0
		ck_eval_call_args(nd)
		if len(list_get(nd.b)) != 0 || nd.c != 0 {
			nodes[n].flags += {.Bad_Arity}
			nodes[n].f = intern(fmt.tprintf("%s() takes no arguments", intern_get(cls.name)))
		}
	} else {
		ck_method_args(n, cls.init)
	}
	return cls.inst_type
}

// `recv.name(args)` where the receiver has the static type Instance(C): a direct call when `name` is a method that nothing
// replaces, else resolved by name at run time.
ck_instance_call :: proc(n: u32, rt: Type_Id) -> Type_Id {
	nd := nodes[n]
	name := nodes[nd.a].b
	cid := int(types[rt].a)
	if ck_is_dunder(name) && !ld_pos_is_lib_or_tp(nd.pos) {
		fatal(nd.pos, "dunder attributes are not supported: '.%s'", intern_get(name))
	}
	args := list_get(nd.b)
	mi := ck_find_method(cid, name)
	if mi != 0 && !cmethods[mi].slot && ck_find_field(cid, name) < 0 && ck_find_cattr(cid, name) < 0 {
		nodes[n].d = u32(Method.User_Direct)
		nodes[n].e = mi
		ck_method_args(n, mi)
		return Type_Id(types[symbols[cmethods[mi].sym].type].a)
	}
	nodes[n].flags -= {.Bad_Arity}
	if nd.c != 0 {
		return ck_user_name_call(n)
	}
	nodes[n].d = u32(Method.Value_Method)
	nodes[n].e = 0
	for arg in args {
		ck_expr(arg, false)
	}
	ck_note_dynamic(name, nd.pos)
	return TY_VALUE
}

// `recv.name(args)` on a receiver of unknown type, `name` being an attribute of some class of the program.
ck_user_name_call :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	name := nodes[nd.a].b
	lib_dunder_call := ld_pos_is_lib_or_tp(nd.pos)
	if ck_is_dunder(name) && !ck_is_special(name) && intern_get(name) != "__new__" && intern_get(name) != "__prepare__" && intern_get(name) != "__mro_entries__" && !lib_dunder_call && !pybridge_enabled {
		fatal(nd.pos, "dunder attributes are not supported: '.%s'", intern_get(name))
	}
	nodes[n].d = u32(Method.Value_Method)
	nodes[n].e = 1 if nd.c != 0 else 2
	for arg in list_get(nd.b) {
		ck_expr(arg, false)
	}
	ck_dynamic_args_maybe_force(nd, name)
	ck_kw_values(nd)
	ck_note_dynamic(name, nd.pos)
	return TY_VALUE
}

// A store through a receiver of unknown class: a method of that name may be replaced on an instance.
ck_mark_value_store :: proc(name: u32) {
	if mlist, ok := ck_methods_by_name[name]; ok {
		for mi in mlist {
			cid := int(cmethods[mi].cls)
			ck_mark_slot(cid, name)
			ck_mark_by_name(cid)
		}
	}
}

// A delete through a receiver of unknown class: every field of that name needs a present flag.
ck_mark_value_delete :: proc(name: u32) {
	for cid in 0 ..< len(classes) {
		ck_mark_deleted(cid, name)
	}
}

// `o.name` as a load, a store target or a `del` target (contract 4 and 6).
ck_attr_access :: proc(n: u32, mode: Ck_Attr_Mode) -> Type_Id {
	nd := nodes[n]
	name := nd.b
	text := intern_get(name)
	if ck_is_sys_name(nd.a) {
		return ck_sys_attr(n, mode)
	}
	if nodes[nd.a].kind == .Super {
		return ck_super_attr(n, mode)
	}
	lib_next_ok := ld_pos_is_lib_or_tp(nd.pos)
	if ck_is_dunder(name) && !(mode == .Load && ck_is_loadable_dunder(name)) && !lib_next_ok && !pybridge_enabled && text != "__wrapped__" && !(mode == .Store && ck_dunder_class_store_ok(n)) { // `__wrapped__`: what functools.wraps / update_wrapper set on a wrapper function
		fatal(nd.pos, "dunder attributes are not supported: '.%s'", text)
	}
	nodes[n].c = 0
	nodes[n].d = ATTR_NONE
	nodes[n].e = 0
	cid, csym := ck_name_class(nd.a)
	if cid >= 0 {
		return ck_class_attr(n, cid, csym, mode)
	}
	if nodes[nd.a].kind == .Name {
		fn_sym, fn_ok := ck_lookup_opt(nodes[nd.a].a, ld_pos_is_lib_or_tp(nodes[nd.a].pos), nodes[nd.a].pos)
		if !fn_ok && !ld_pos_is_lib_or_tp(nodes[nd.a].pos) {
			fn_sym = ck_lookup(nodes[nd.a].a, nodes[nd.a].pos)
			fn_ok = true
		}
		if fn_ok && symbols[fn_sym].kind == .Func {
		// posixpath.py: `splitext.__doc__ = genericpath._splitext.__doc__`; a function keeps the attributes set on it in a table (func_attrs)
		if ld_pos_is_lib_or_tp(nd.pos) || text == "__annotate__" || text == "__annotations__" {
			nodes[n].d = ATTR_DYNAMIC
			ck_expr(nd.a, false)
			return TY_VALUE
		}
		fatal(nd.pos, "attributes of functions are not supported: '%s.%s' (a function cannot have attributes)", intern_get(nodes[nd.a].a), text)
		}
	}
	ot := ck_expr(nd.a, false)
	if ot == TY_INVALID {
		return TY_INVALID
	}
	#partial switch types[ot].kind {
	case .Instance:
		if text == "__dict__" {
			fatal(nd.pos, "dunder attributes are not supported: '.__dict__' of an instance (the attributes of an instance of a class of the program are not kept in a dict that a program can read or change)")
		}
		return ck_instance_attr(n, int(types[ot].a), mode)
	case .Value:
		if ot == TY_COMPLEX && mode == .Load && (text == "real" || text == "imag") {
			nodes[n].d = ATTR_DYNAMIC
			return TY_FLOAT
		}
		if mode == .Load && (ck_py_only_name(name) || ck_unimpl_name(name)) && !(tm_bound_name(text) && !ck_unimpl_name(name)) && !ld_pos_is_lib_or_tp(nd.pos) && !pybridge_enabled {
			fatal(nd.pos, "attribute '.%s' of a builtin type is not supported: a value of unknown type could hold an int, str, list or dict, whose '%s' is not implemented", text, text)
		}
		nodes[n].d = ATTR_DYNAMIC
		#partial switch mode {
		case .Store:
			ck_mark_value_store(name)
		case .Del:
			ck_mark_value_delete(name)
		}
		return TY_VALUE
	case .None, .Bool, .Int, .Float, .Str, .List, .Dict, .Tuple, .Num:
		if mode == .Load {
			if (types[ot].kind == .Int || types[ot].kind == .Bool) && (text == "real" || text == "imag" || text == "numerator" || text == "denominator") {
				nodes[n].d = ATTR_DYNAMIC
				return TY_INT
			}
			if types[ot].kind == .Float && (text == "real" || text == "imag") {
				nodes[n].d = ATTR_DYNAMIC
				return TY_FLOAT
			}
			if types[ot].kind == .Num && (text == "real" || text == "imag") {
				nodes[n].d = ATTR_DYNAMIC
				return TY_VALUE
			}
		}
		// A file of the Lib may keep a bound method in a variable (heapq.merge: `h_append = h.append`): the run time binds it (BM_NAMES)
		if mode == .Load && (text == "__new__" || ((n == ck_method_value_node || ld_pos_is_lib_or_tp(nd.pos)) && tm_bound_name(text))) {
			nodes[n].d = ATTR_DYNAMIC
			return TY_VALUE
		}
		// A store or a delete on a value of a builtin type: no such value has a __dict__, so rt_val_setattr / rt_val_delattr raise CPython's
		// AttributeError at run time (a load stays a compile error, as the name cannot exist). No class of the program can be the receiver.
		if mode != .Load || ld_pos_is_lib_or_tp(nd.pos) {
			nodes[n].d = ATTR_DYNAMIC
			return TY_VALUE
		}
	}
	return ck_terr_py(nd.pos, "AttributeError", fmt.aprintf("'%s' object has no attribute '%s'", ck_pyname(ot), text), "'%s' object has no attribute '%s'", ck_pyname(ot), text)
}

// The callee Attribute node of the call that ck_dynamic_call is checking (a call with `*xs` or `**d`), or 0: a method of an instance may be
// read there, because the call looks it up by name at run time (rt_val_getattr), as it does for a receiver of unknown type.
ck_method_value_node: u32

ck_instance_attr :: proc(n: u32, cid: int, mode: Ck_Attr_Mode) -> Type_Id {
	nd := nodes[n]
	name := nd.b
	fi := ck_find_field(cid, name)
	if fi >= 0 {
		nodes[n].d = ATTR_FIELD
		nodes[n].e = u32(fi)
		if mode == .Del {
			ck_mark_deleted(cid, name)
		}
		return TY_VALUE
	}
	nodes[n].d = ATTR_DYNAMIC
	mi := ck_find_method(cid, name)
	switch mode {
	case .Load:
		if mi != 0 {
			if n != ck_method_value_node {
				fatal(nd.pos, "methods cannot be used as values: call '%s.%s(...)' instead of reading it", intern_get(classes[cid].display_name), intern_get(name))
			}
			ck_note_dynamic(name, nd.pos)
		}
	case .Store:
		if mi != 0 {
			ck_mark_slot(cid, name)
			ck_mark_by_name(cid)
		} else {
			ck_mark_outside(cid, name)
		}
	case .Del:
	}
	return TY_VALUE
}

// `C.name` where C is a class: a class attribute, or a method slot that a store replaces.
ck_class_attr :: proc(n: u32, cid: int, csym: u32, mode: Ck_Attr_Mode) -> Type_Id {
	nd := nodes[n]
	name := nd.b
	ck_class_ref(nd.a, csym)
	mi := ck_find_method(cid, name)
	switch mode {
	case .Load:
		if mi != 0 && !classes[cid].dyn {
			fatal(nd.pos, "methods cannot be used as values: call '%s' on an instance instead of reading '%s.%s'", intern_get(name), intern_get(classes[cid].display_name), intern_get(name))
		}
	case .Store:
		if mi != 0 {
			ck_mark_slot(cid, name)
			nodes[n].d = ATTR_CLASS_SLOT
			nodes[n].c = u32(cid)
			nodes[n].e = mi
			return TY_VALUE
		}
		ck_mark_cattr(cid, name)
	case .Del:
		fatal(nd.pos, "deleting a class attribute is not supported: del %s.%s", intern_get(classes[cid].display_name), intern_get(name))
	}
	if ci := ck_find_cattr(cid, name); ci >= 0 {
		if mode == .Load && classes[cid].dyn {
			nodes[n].d = ATTR_DYNAMIC // the runtime lookup walks the bases and applies descriptors (classmethod binds the class)
			return TY_VALUE
		}
		nodes[n].d = ATTR_CLASS_ATTR
		nodes[n].c = u32(cid)
		nodes[n].e = u32(ci)
	} else {
		nodes[n].d = ATTR_DYNAMIC
	}
	return TY_VALUE
}
// ---- hasattr / getattr / setattr / delattr ----

// The four builtins (contract 5). With a constant name they act like `o.name`, `o.name = v`, a presence test and `del o.name`.
ck_attr_builtin :: proc(n: u32, b: Builtin, fname: string) -> Type_Id {
	nd := nodes[n]
	lo, hi := 2, 2
	#partial switch b {
	case .Getattr:
		hi = 3
	case .Setattr:
		lo, hi = 3, 3
	}
	args := ck_args(nd, fname, lo, hi)
	ot := ck_expr(args[0], false)
	nt := ck_expr(args[1], false)
	for extra_arg in args[2:] {
		ck_expr(extra_arg, false)
	}
	if nt != TY_INVALID && nt != TY_STR && nt != TY_VALUE {
		ck_terr(nodes[args[1]].pos, "attribute name must be string, not '%s'", ck_pyname(nt))
	}
	nodes[n].d = ATTR_COMPUTED
	nodes[n].e = 0
	instance_class := -1
	if ot != TY_INVALID && types[ot].kind == .Instance {
		instance_class = int(types[ot].a)
	}
	// A receiver of a builtin static type (never an instance): setattr / delattr raise CPython's AttributeError at run time (rt_val_setattr), and
	// getattr / hasattr of the data attributes real, imag, numerator and denominator of a number work (rt_meth.inc, builtin_data_attr).
	builtin_recv := false
	numeric_data := false
	if ot != TY_INVALID {
		#partial switch types[ot].kind {
		case .None, .Bool, .Int, .Float, .Str, .List, .Dict, .Tuple, .Num:
			builtin_recv = true
		case .Value:
			if ot == TY_COMPLEX {
				builtin_recv = true
			}
		}
		if nodes[args[1]].kind == .Str_Lit {
			text := intern_get(nodes[args[1]].a)
			#partial switch types[ot].kind {
			case .Int, .Bool:
				numeric_data = text == "real" || text == "imag" || text == "numerator" || text == "denominator"
			case .Float, .Num:
				numeric_data = text == "real" || text == "imag"
			case .Value:
				if ot == TY_COMPLEX {
					numeric_data = text == "real" || text == "imag"
				}
			}
		}
	}
	if (b == .Setattr || b == .Delattr) && ot != TY_INVALID && ot != TY_VALUE && instance_class < 0 && !builtin_recv && types[ot].kind != .Class_Obj {
		if nodes[args[1]].kind == .Str_Lit {
			// python3 words it as a missing __dict__ (a name that the type really has says "read-only" instead: not told apart here)
			py_msg := fmt.aprintf("'%s' object has no attribute '%s' and no __dict__ for setting new attributes", ck_pyname(ot), intern_get(nodes[args[1]].a))
			return ck_terr_py(nd.pos, "AttributeError", py_msg, "%s() of an attribute of a value of type %s is not supported: only instances of classes have attributes that can be set or deleted", fname, ck_pyname(ot))
		}
		return ck_terr(nd.pos, "%s() of an attribute of a value of type %s is not supported: only instances of classes have attributes that can be set or deleted", fname, ck_pyname(ot))
	}
	if nodes[args[1]].kind == .Str_Lit {
		cname := nodes[args[1]].a
		// a special method name (`__add__`, `__pow__` ...) may be tested with hasattr (exact) and read in a CPython Lib file; in the program's own files a
		// read of one from a builtin value ends in the abort of builtin_attr (or in the complex result of `**` of a float subclass), so only the
		// dunders that a load may read are accepted there
		in_lib := ld_pos_is_lib_or_tp(nd.pos)
		special_read_ok := b == .Hasattr || in_lib
		is_mod_init := b == .Setattr && ((nodes[args[0]].kind == .Name && intern_get(nodes[args[0]].a) == "__canopy_m") ||
			(nodes[args[0]].kind == .Call && nodes[nodes[args[0]].a].kind == .Name && intern_get(nodes[nodes[args[0]].a].a) == "__canopy_mkmod"))
		if ck_is_dunder(cname) && !in_lib && !is_mod_init && !((b == .Hasattr || b == .Getattr) && (ck_is_loadable_dunder(cname) || (ck_is_special(cname) && special_read_ok))) {
			fatal(nodes[args[1]].pos, "dunder attributes are not supported: '%s'", intern_get(cname))
		}
		nodes[n].d = ATTR_DYNAMIC
		if (b == .Hasattr || b == .Getattr) && instance_class < 0 && !numeric_data && (ck_py_only_name(cname) || ck_unimpl_name(cname)) && !(tm_bound_name(intern_get(cname)) && !ck_unimpl_name(cname)) {
			fatal(nodes[args[1]].pos, "%s() of the builtin attribute '%s' is not supported: it is not implemented for ints, strs, lists or dicts", fname, intern_get(cname))
		}
		if instance_class >= 0 {
			fi := ck_find_field(instance_class, cname)
			if fi >= 0 {
				nodes[n].d = ATTR_FIELD
				nodes[n].e = u32(fi)
				if b == .Delattr {
					ck_mark_deleted(instance_class, cname)
				}
			} else if b == .Setattr {
				if ck_find_method(instance_class, cname) != 0 {
					ck_mark_slot(instance_class, cname)
					ck_mark_by_name(instance_class)
				} else {
					ck_mark_outside(instance_class, cname)
				}
			}
		} else if ot != TY_INVALID && !builtin_recv {
			#partial switch b {
			case .Setattr:
				ck_mark_value_store(cname)
			case .Delattr:
				ck_mark_value_delete(cname)
			}
		}
	} else if (b == .Setattr || b == .Delattr) && !builtin_recv {
		if instance_class >= 0 {
			ck_mark_by_name(instance_class)
			if b == .Delattr && !ck_cls_all_flags[instance_class] {
				ck_cls_all_flags[instance_class] = true
				ck_changed = true
			}
		} else {
			if !ck_all_cls_by_name {
				ck_all_cls_by_name = true
				for cid in 0 ..< len(classes) {
					ck_mark_by_name(cid)
				}
			}
			if b == .Delattr && !ck_all_cls_all_flags {
				ck_all_cls_all_flags = true
				for cid in 0 ..< len(classes) {
					if !ck_cls_all_flags[cid] {
						ck_cls_all_flags[cid] = true
						ck_changed = true
					}
				}
			}
		}
	}
	#partial switch b {
	case .Hasattr:
		return TY_BOOL
	case .Getattr:
		// the bound method that getattr returns is called through a Value: its parameters take every tag they allow
		if nodes[args[1]].kind == .Str_Lit {
			if mlist, ok := ck_methods_by_name[nodes[args[1]].a]; ok {
				for m_idx in mlist {
					ck_open_method(int(m_idx))
				}
			}
		} else if !ck_all_methods_opened {
			ck_all_methods_opened = true
			for mi in 1 ..< len(cmethods) {
				ck_open_method(mi)
			}
		}
		return TY_VALUE
	}
	return TY_NONE
}
// The docstring the compiler of CPython 3.13 and later stores in __doc__: expandtabs is not modelled (a tab makes it fail), the leading spaces of the
// first line are removed, and the smallest indentation of the later non-blank lines is removed from each of them.
ck_clean_doc :: proc(s: string) -> (string, bool) {
	for c in transmute([]u8)s {
		if c == '\t' {
			return "", false
		}
	}
	n := len(s)
	p := 0
	for p < n {
		c := s[p]
		p += 1
		if c == '\n' {
			break
		}
	}
	margin := max(int)
	for p < n {
		start := p
		for p < n && s[p] == ' ' {
			p += 1
		}
		if p < n && s[p] != '\n' {
			margin = min(margin, p - start)
		}
		for p < n {
			c := s[p]
			p += 1
			if c == '\n' {
				break
			}
		}
	}
	if margin == max(int) {
		margin = 0
	}
	out := make([dynamic]u8, 0, n, context.temp_allocator)
	p = 0
	for p < n && s[p] == ' ' {
		p += 1
	}
	for p < n {
		c := s[p]
		p += 1
		append(&out, c)
		if c == '\n' {
			break
		}
	}
	for p < n {
		for i := 0; i < margin; i += 1 {
			if p < n && s[p] == ' ' {
				p += 1
			} else {
				break
			}
		}
		for p < n {
			c := s[p]
			p += 1
			append(&out, c)
			if c == '\n' {
				break
			}
		}
	}
	return string(out[:]), true
}
// `globals()[<constant>]` where the constant names a module attribute that the script has without defining it. __doc__ is the module docstring (or
// None): the node becomes that str constant or None. __name__, __package__ and __spec__ are read by the runtime and cannot be assigned; __file__,
// __loader__ and __builtins__ have values canopy cannot give (a compile error); __cached__ is not in the globals of a script run directly (the runtime
// raises the KeyError). Returns handled = true when the node was decided here.
ck_globals_module_attr :: proc(n: u32, key: u32, store: bool) -> (Type_Id, bool) {
	text := intern_get(key)
	pos := nodes[n].pos
	switch text {
	case "__doc__":
		if store {
			fatal(pos, "globals()['__doc__'] = v is not supported: assigning the module docstring through globals() is not supported")
		}
		if strip_docstrings {
			nodes[n] = Node{kind = .None_Lit, pos = pos}
			return TY_NONE, true
		}
		doc := u32(0)
		stmts := list_get(nodes[module_root].a)
		if len(stmts) > 0 {
			first := stmts[0]
			in_main := len(ld_modules) <= 1 || first < ld_modules[0].node_end
			if in_main && nodes[first].kind == .Expr_Stmt && nodes[nodes[first].a].kind == .Str_Lit {
				doc = nodes[first].a
			}
		}
		if doc == 0 {
			nodes[n] = Node{kind = .None_Lit, pos = pos}
			return TY_NONE, true
		}
		clean, ok := ck_clean_doc(intern_get(nodes[doc].a))
		if !ok {
			fatal(pos, "globals()['__doc__'] is not supported when the module docstring contains a tab character")
		}
		lit := nodes[doc]
		lit.pos = pos
		lit.a = intern(clean)
		nodes[n] = lit
		return TY_STR, true
	case "__file__":
		fatal(pos, "globals()['__file__'] is not supported: its value is the path the script was started with, which is not known when the program is compiled")
	case "__loader__":
		fatal(pos, "globals()['__loader__'] is not supported: it is an importer object of CPython, which canopy does not have")
	case "__builtins__":
		fatal(pos, "globals()['__builtins__'] is not supported: it is the builtins module, which canopy does not have")
	case "__name__", "__package__", "__spec__":
		if store {
			fatal(pos, "globals()['%s'] = v is not supported: the module attributes of the script cannot be assigned through globals()", text)
		}
	}
	return TY_INVALID, false
}

// ---- globals()[key] ----

ck_is_globals_call :: proc(n: u32) -> bool {
	nd := nodes[n]
	if nd.kind != .Call || nodes[nd.a].kind != .Name {
		return false
	}
	found := ck_lookup(nodes[nd.a].a, nodes[nd.a].pos)
	return symbols[found].kind == .Builtin && symbols[found].builtin == .Globals
}

// `globals()[key]` as a load or as a store target (contract 6).
ck_globals_subscript :: proc(n: u32, mode: Ck_Sub_Mode) -> Type_Id {
	nd := nodes[n]
	call := nodes[nd.a]
	#partial switch mode {
	case .Del:
		fatal(nd.pos, "globals() is only supported as globals()[name]: deleting a global through it is not supported")
	case .Aug:
		fatal(nd.pos, "globals() is only supported as globals()[name]: augmented assignment through it is not supported")
	}
	if len(list_get(call.b)) != 0 || call.c != 0 {
		fatal(call.pos, "globals() takes no arguments")
	}
	nodes[nd.a].builtin = .Globals
	nodes[nd.a].type = TY_INVALID
	nodes[nd.a].d = 0
	kt := ck_expr(nd.b, false)
	if kt != TY_INVALID && kt != TY_STR && kt != TY_VALUE {
		ck_terr(nodes[nd.b].pos, "globals() keys must be str (got %s)", ck_pyname(kt))
	}
	nodes[n].c = GLOBALS_ACCESS
	nodes[n].d = 0
	nodes[n].e = 0
	store := mode == .Store
	if nodes[nd.b].kind == .Str_Lit {
		key := nodes[nd.b].a
		nodes[n].d = key
		if _, user := ck_glob_get(key); store || !user {
			if r, handled := ck_globals_module_attr(n, key, store); handled {
				return r
			}
		}
		if ck_sys_imported && key == ck_nm.sys {
			fatal(nodes[nd.b].pos, "globals()['sys'] is not supported: the imported module 'sys' is not a value")
		}
		if found, exists := ck_glob_get(key); exists && store && symbols[found].kind == .Class {
			fatal(nodes[nd.b].pos, "the class '%s' cannot be replaced through globals(): a class name cannot be rebound", intern_get(key))
		}
		if found, exists := ck_glob_get(key); exists && (symbols[found].kind == .Global || symbols[found].kind == .Func) {
			nodes[n].e = found
		}
		names := &ck_glob_read_names
		if store {
			names = &ck_glob_write_names
		}
		if !names^[key] {
			names^[key] = true
			ck_changed = true
		}
		// a name that globals() reads must be addressable too: a def becomes a slot, a variable becomes a Value
		if !ck_slot_forced[key] {
			ck_slot_forced[key] = true
			ck_changed = true
		}
		if ck_var_types[ck_key(0, key)] != TY_VALUE {
			ck_var_types[ck_key(0, key)] = TY_VALUE
			ck_changed = true
		}
	} else if store {
		if source_is_combined && ld_pos_is_lib_or_tp(nd.pos) {
			if !ck_glob_write_any_lib {
				ck_glob_write_any_lib = true
				ck_changed = true
			}
		} else if !ck_glob_write_any {
			ck_glob_write_any = true
			ck_changed = true
		}
		if !ck_slot_forced_all {
			ck_slot_forced_all = true
			ck_changed = true
		}
	} else {
		if source_is_combined && ld_pos_is_lib_or_tp(nd.pos) {
			if !ck_glob_read_any_lib {
				ck_glob_read_any_lib = true
				ck_changed = true
			}
		} else if !ck_glob_read_any {
			ck_glob_read_any = true
			ck_changed = true
		}
		if !ck_slot_forced_all {
			ck_slot_forced_all = true
			ck_changed = true
		}
	}
	return TY_VALUE
}

// The end of a round: which module-level names globals()[...] can address, and the types that a store forces to Value.
ck_class_finish :: proc() {
	done := 0
	total := len(ck_glob_names)
	for name in ck_glob_names {
		sym, _ := ck_glob_get(name)
		done += 1
		if (done & 63) == 0 && progress_stage_due() {
			progress_stage_update("%s: globals (%d/%d)", ck_round_label(ck_progress_round), done, total)
		}
		s := &symbols[sym]
		has_node := (s.kind == .Global || s.kind == .Func || s.kind == .Class) && s.node != 0 && int(s.node) < len(nodes)
		is_lib_sym := ck_has_prefix(intern_get(name), "__canopy_") || (has_node && ld_pos_is_lib_or_tp(nodes[s.node].pos))
		read_any := ck_glob_read_any || (is_lib_sym && ck_glob_read_any_lib)
		write_any := ck_glob_write_any || (is_lib_sym && ck_glob_write_any_lib)
		eval_vis := ck_eval_globals && !ck_has_prefix(intern_get(name), "__canopy_") &&
			!(source_is_combined && has_node && ld_in_lib(path_at(nodes[s.node].pos)))
		if s.kind == .Class {
			// registered when a read can address the class, or a computed store could (the runtime aborts a store that names it)
			s.glob = GLOB_READ if read_any || ck_glob_read_names[name] || write_any || eval_vis else 0
			continue
		}
		if s.kind != .Global && s.kind != .Func {
			continue
		}
		bits: u8
		if read_any || ck_glob_read_names[name] || eval_vis {
			bits |= GLOB_READ
		}
		if write_any || ck_glob_write_names[name] || eval_vis {
			bits |= GLOB_WRITE
		}
		s.glob = bits
		if bits == 0 || s.kind != .Global {
			continue
		}
		if bits & GLOB_READ != 0 {
			s.needs_set_flag = true // globals()[name] before the first assignment is a KeyError: the emitter registers the flag
		}
		if ck_declared[sym] {
			if is_lib_sym {
				if s.type != TY_VALUE {
					ck_force_value_sym(sym)
					ck_changed = true
				}
				continue
			}
			explicit_glob := read_any || write_any || ck_glob_read_names[name] || ck_glob_write_names[name]
			if explicit_glob {
				if bits & GLOB_READ != 0 && s.type != TY_VALUE {
					fatal(nodes[s.node].pos, "the declared module variable '%s' cannot be read through globals(): remove its annotation", intern_get(name))
				}
				if write_any {
					fatal(nodes[s.node].pos, "the declared module variable '%s' cannot be replaced through globals() with a computed key: remove its annotation", intern_get(name))
				}
			} else if eval_vis && s.type != TY_VALUE {
				ck_force_value_sym(sym)
				ck_changed = true
			}
		} else if ck_var_types[ck_key(0, name)] != TY_VALUE {
			ck_var_types[ck_key(0, name)] = TY_VALUE
			ck_changed = true
		}
	}
}

// Exactly `lo`..`hi` positional arguments and no keywords.
ck_args :: proc(nd: Node, name: string, lo, hi: int) -> []u32 {
	if nd.c != 0 {
		fatal(nd.pos, "%s() does not take keyword arguments", name)
	}
	args := list_get(nd.b)
	if len(args) < lo || len(args) > hi {
		if lo == hi {
			fatal(nd.pos, "%s() takes exactly %d argument(s) but %d were given", name, lo, len(args))
		}
		fatal(nd.pos, "%s() takes %d to %d arguments but %d were given", name, lo, hi, len(args))
	}
	return args
}

ck_ascii_literal :: proc(n: u32) -> bool {
	if nodes[n].kind != .Str_Lit {
		return false
	}
	for b in transmute([]u8)intern_get(nodes[n].a) {
		if b >= 0x80 {
			return false
		}
	}
	return true
}

// The kind bit of one `isinstance` type argument: int, float, bool, str, list, dict or tuple.
// Special methods that a class may define (the runtime calls them through the class slots); `__init__` is the constructor.
CK_SPECIAL_METHODS :: [?]string {
	"__init__", "__str__", "__repr__", "__eq__", "__ne__", "__lt__", "__le__", "__gt__", "__ge__", "__hash__", "__len__", "__bool__",
	"__contains__", "__getitem__", "__setitem__", "__delitem__", "__iter__", "__next__", "__call__", "__neg__", "__pos__", "__abs__",
	"__invert__", "__add__", "__sub__", "__mul__", "__truediv__", "__floordiv__", "__mod__", "__pow__", "__and__", "__or__", "__xor__",
	"__lshift__", "__rshift__", "__radd__", "__rsub__", "__rmul__", "__rtruediv__", "__rfloordiv__", "__rmod__", "__rpow__", "__rand__",
	"__ror__", "__rxor__", "__rlshift__", "__rrshift__", "__iadd__", "__isub__", "__imul__", "__itruediv__", "__ifloordiv__",
	"__imod__", "__ipow__", "__iand__", "__ior__", "__ixor__", "__ilshift__", "__irshift__", "__int__", "__float__", "__complex__", "__index__",
	"__matmul__", "__rmatmul__", "__imatmul__",
	"__divmod__", "__rdivmod__", "__round__", "__bytes__",
	"__enter__", "__exit__",
	"__aenter__", "__aexit__", "__aiter__", "__anext__", "__await__",
	"__del__", "__dir__",
}

ck_is_special :: proc(name: u32) -> bool {
	text := intern_get(name)
	for known in CK_SPECIAL_METHODS {
		if known == text {
			return true
		}
	}
	return false
}

// The dunder names that `o.name` may read (a class, `type(x).__name__` is handled elsewhere).
ck_is_loadable_dunder :: proc(name: u32) -> bool {
	text := intern_get(name)
	return text == "__class__" || text == "__name__" || text == "__mro__" || text == "__bases__" || text == "__qualname__" || text == "__module__" ||
		text == "__args__" || text == "__origin__" || text == "__parameters__" ||
		text == "__new__" || text == "__prepare__" || text == "__isabstractmethod__" || text == "__abstractmethods__" ||
		text == "__func__" || text == "__self__" || text == "__objclass__" || text == "__members__" || text == "__mro_entries__" ||
		text == "__get__" || text == "__set__" || text == "__delete__" || text == "__notes__" ||
		text == "__doc__" ||
		text == "__all__" ||
		text == "__cause__" || text == "__context__" || text == "__suppress_context__" || text == "__traceback__" || text == "__dict__" || text == "__slots__" || text == "__match_args__" ||
		text == "__bound__" || text == "__constraints__" || text == "__covariant__" || text == "__contravariant__" ||
		text == "__infer_variance__" || text == "__default__" || text == "__type_params__" || text == "__value__" ||
		text == "__orig_bases__" || text == "__orig_class__" || text == "__annotations__" || text == "__annotate__" ||
		text == "__metadata__" || text == "__total__" || text == "__required_keys__" || text == "__optional_keys__" ||
		text == "__readonly_keys__" || text == "__mutable_keys__" || text == "__closed__" || text == "__extra_items__" ||
		text == "__supertype__" || text == "__typing_subst__" || text == "__typing_prepare_subst__" ||
		text == "__typing_unpacked_tuple_args__" || text == "__typing_is_unpacked_typevartuple__" ||
		text == "__forward_arg__" || text == "__forward_code__" || text == "__forward_evaluated__" ||
		text == "__forward_value__" || text == "__forward_is_argument__" || text == "__forward_is_class__" ||
		text == "__forward_module__" || text == "__no_type_check__" || text == "__override__" ||
		text == "__code__" || text == "__await__" || text == "__aiter__" || text == "__anext__" ||
		text == "__package__" || text == "__loader__" || text == "__spec__" ||
		text == "__displayhook__" || text == "__excepthook__" || text == "__stdin__" || text == "__stdout__" || text == "__stderr__"
}

ck_is_exc_name :: proc(text: string) -> bool {
	for known in CK_EXC_NAMES {
		if known == text {
			return true
		}
	}
	return false
}

// After the classes exist: resolve the base classes and decide which classes are hierarchy classes (`dyn`).
// True when the program calls type(name, bases, namespace): classes are then created at run time (runtime/rt_cls.inc).
// Can the node read the `__dict__` of an instance: `x.__dict__` where x is not the name of a class (a class name is the mappingproxy of a
// class, which is another read), or getattr / hasattr with the name "__dict__" or with a name that is computed? An instance then holds its
// attributes in the attribute table that the dict is made of (runtime/rt_obj.inc, obj_dict), which only a hierarchy class does: no C struct fields.
ck_reads_instance_dict :: proc(nd: Node, dict_id: u32) -> bool {
	#partial switch nd.kind {
	case .Attribute:
		if nd.b == dict_id {
			recv := nodes[nd.a]
			if recv.kind != .Name {
				return true
			}
			if _, is_cls := ck_class_ids[recv.a]; !is_cls {
				return true
			}
		}
	case .Call:
		callee := nodes[nd.a]
		if callee.kind == .Name && (callee.a == intern("getattr") || callee.a == intern("hasattr")) {
			args := list_get(nd.b)
			if len(args) >= 2 && (nodes[args[1]].kind != .Str_Lit || nodes[args[1]].a == dict_id) {
				return true
			}
		}
	}
	return false
}

ck_runtime_classes :: proc() -> bool {
	type_id := intern("type")
	dict_id := intern("__dict__")
	for nd in nodes {
		if nd.kind == .Call && nodes[nd.a].kind == .Name && nodes[nd.a].a == type_id && len(list_get(nd.b)) == 3 {
			return true
		}
		if nd.kind == .Func_Def && rtc_body_name(nd.a) {
			return true
		}
		if ck_reads_instance_dict(nd, dict_id) {
			return true
		}
	}
	return false
}

ck_class_hierarchy :: proc() {
	for cid in 0 ..< len(classes) {
		cls := &classes[cid]
		nd := nodes[cls.node]
		for b in list_get(nd.e) {
			bn := nodes[b]
			if bn.kind != .Name {
				if native_base, is_native := native_class_base(b); is_native {
					append(&cls.bases, native_base)
					continue
				}
				fatal(bn.pos, "unsupported base class: only classes defined in this program, built-in exception classes and 'object' can be used as bases")
			}
			text := intern_get(bn.a)
			if bcid, known := ck_class_ids[bn.a]; known {
				if bcid >= cid {
					fatal(bn.pos, "class '%s' is used as a base class before its definition", text)
				}
				append(&cls.bases, Class_Base{cid = bcid})
			} else if text == "object" {
				continue
			} else if ck_is_exc_name(text) {
				append(&cls.bases, Class_Base{cid = -1, name = bn.a})
			} else {
				fatal(bn.pos, "unsupported base class '%s': only classes defined in this program, built-in exception classes and 'object' can be used as bases", text)
			}
		}
		if len(cls.bases) > 0 || nd.f != 0 {
			cls.dyn = true
		}
		if .Decorated in nd.flags {
			cls.dyn = true // property / classmethod / staticmethod / decorated methods are descriptors that live on the class: attribute access goes through the runtime
		}
		for stmt in list_get(nd.b) {
			sn := nodes[stmt]
			if sn.kind == .Func_Def && sn.a != ck_init_name && ck_is_dunder(sn.a) {
				cls.dyn = true
			}
		}
	}
	// A method read as a value (`g = a.f`, `Leaf.who`) or called through its class (`A.f(a, 1)`) needs run-time dispatch too:
	// the classes that define a method of that name (or the named class) become hierarchy classes.
	is_callee := make([]bool, len(nodes), context.temp_allocator)
	for nd in nodes {
		if nd.kind == .Call {
			is_callee[nd.a] = true
		}
	}
	non_callee_attrs := make(map[u32]struct{}, 256, context.temp_allocator)
	for nd, i in nodes {
		if nd.kind != .Attribute || ck_is_dunder(nd.b) {
			continue
		}
		if is_callee[i] {
			recv := nodes[nd.a]
			if recv.kind == .Name {
				if rcid, is_cls := ck_class_ids[recv.a]; is_cls {
					classes[rcid].dyn = true
				}
			}
			continue
		}
		non_callee_attrs[nd.b] = {}
	}
	if len(non_callee_attrs) > 0 {
		for cid in 0 ..< len(classes) {
			if classes[cid].dyn {
				continue
			}
			for stmt in list_get(nodes[classes[cid].node].b) {
				if nodes[stmt].kind == .Func_Def && nodes[stmt].a in non_callee_attrs {
					classes[cid].dyn = true
					break
				}
			}
		}
	}
	for cid := len(classes) - 1; cid >= 0; cid -= 1 {
		if ck_runtime_classes() {
			classes[cid].dyn = true // a program that creates classes at run time: every class is a hierarchy class, so that a run-time class can derive from it
		}
		if classes[cid].dyn {
			for b in classes[cid].bases {
				if b.cid >= 0 {
					classes[b.cid].dyn = true
				}
			}
		}
	}
	for cid in 0 ..< len(classes) {
		if classes[cid].dyn {
			classes[cid].inst_type = TY_VALUE
		}
	}
}

// `C(args)` of a hierarchy class: the runtime builds the instance (class_construct: allocation, then the first __init__ along the MRO).
ck_construct_dyn :: proc(n: u32, cid: int) -> Type_Id {
	nd := nodes[n]
	for arg in list_get(nd.b) {
		ck_expr(arg, false)
	}
	ck_kw_values(nd)
	nodes[n].flags -= {.Bad_Arity}
	nodes[n].f = 0
	nodes[n].d = u32(Method.Construct_Dyn)
	nodes[n].e = u32(cid)
	ck_note_init_chain(cid, nd.pos)
	return TY_VALUE
}

// The values of the keyword arguments of a call (Call.c: a list of name, value pairs) are expression operands.
ck_kw_values :: proc(nd: Node) {
	kws := list_get(nd.c)
	for k := 1; k < len(kws); k += 2 {
		ck_expr(kws[k], false)
	}
}

// A construction runs the __init__ of the class or of one of its base classes: the execution-order rule counts each as called.
ck_note_init_chain :: proc(cid: int, pos: u32) {
	for m in classes[cid].methods {
		if cmethods[m].name == ck_init_name {
			ck_note_callee(cmethods[m].sym, pos)
		}
	}
	for b in classes[cid].bases {
		if b.cid >= 0 {
			ck_note_init_chain(b.cid, pos)
		}
	}
}

// The Super node `sup` of `super().name`: its class and receiver are resolved; returns the class id.
ck_super_prepare :: proc(sup: u32) -> int {
	sn := nodes[sup]
	cid, csym := ck_name_class(sn.a)
	if cid < 0 {
		// `super()` in a method of a run-time class (the class is the value of a hidden variable), or super(K, self) with a class that is a
		// value: the runtime finds it along the MRO of the receiver (rt_super_call_v)
		ck_expr(sn.a, false)
		ck_expr(sn.b, false)
		nodes[sup].c = 0
		nodes[sup].type = TY_INVALID
		return -1
	}
	if !classes[cid].dyn {
		fatal(sn.pos, "super(): the class '%s' is not part of an inheritance hierarchy", intern_get(classes[cid].display_name))
	}
	ck_class_ref(sn.a, csym)
	ck_expr(sn.b, false)
	nodes[sup].c = u32(cid + 1)
	nodes[sup].type = TY_INVALID
	return cid
}

// `super().name(args)`: the method is looked up along the MRO of the receiver's class after the class of the super() call.
ck_super_call :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	callee := nodes[nd.a]
	cid := ck_super_prepare(callee.a)
	for arg in list_get(nd.b) {
		ck_expr(arg, false)
	}
	ck_kw_values(nd)
	nodes[nd.a].type = TY_INVALID
	nodes[nd.a].c = 0
	nodes[n].builtin = .None
	nodes[n].d = u32(Method.Super_Call)
	nodes[n].e = u32(max(cid, 0))
	ck_note_dynamic(callee.b, nd.pos)
	return TY_VALUE
}

// `super().name` read as a value (a bound method or an attribute found after the class on the MRO).
ck_super_attr :: proc(n: u32, mode: Ck_Attr_Mode) -> Type_Id {
	nd := nodes[n]
	if mode != .Load {
		fatal(nd.pos, "cannot assign to or delete an attribute of super()")
	}
	cid := ck_super_prepare(nd.a)
	nodes[n].d = ATTR_SUPER
	nodes[n].c = u32(max(cid, 0))
	nodes[n].e = 0
	return TY_VALUE
}

// The kind bit of one `isinstance` type argument: int, float, bool, str, list, dict or tuple.
ck_isa_bit :: proc(t: u32) -> u32 {
	tn := nodes[t]
	if tn.kind == .None_Lit {
		return ISA_NONE
	}
	if tn.kind == .Name {
		if intern_get(tn.a) == "object" {
			nodes[t].type = TY_INVALID
			return ISA_OBJECT
		}
		bit: u32
		#partial switch Name_Id(tn.a) {
		case .Int:
			bit = ISA_INT
		case .Float:
			bit = ISA_FLOAT
		case .Bool:
			bit = ISA_BOOL
		case .Str:
			bit = ISA_STR
		}
		if bit == 0 {
			if tn.a == ck_nm.list {
				bit = ISA_LIST
			} else if tn.a == ck_nm.dict {
				bit = ISA_DICT
			} else if tn.a == ck_nm.tuple {
				bit = ISA_TUPLE
			}
		}
		if bit == 0 {
			switch intern_get(tn.a) {
			case "bytes":
				bit = ISA_BYTES
			case "bytearray":
				bit = ISA_BYTEARRAY
			case "memoryview":
				bit = ISA_MEMVIEW
			case "complex":
				bit = ISA_COMPLEX
			}
		}
		if bit != 0 {
			nodes[t].type = TY_INVALID
			nodes[t].b, _ = ck_glob_get(tn.a)
			return bit
		}
		if class_id, class_sym := ck_name_class(t); class_id >= 0 {
			ck_class_ref(t, class_sym)
			return ISA_CLASS
		}
		if exc_sym := ck_lookup(tn.a, tn.pos); symbols[exc_sym].kind == .Builtin && symbols[exc_sym].builtin == .Exc_Class {
			nodes[t].b = exc_sym
			nodes[t].c = 0
			return ISA_CLASS
		}
		fatal(tn.pos, "isinstance() argument 2 must be int, float, bool, str, list, dict, tuple, a class or a tuple of those (got '%s')", intern_get(tn.a))
	}
	fatal(tn.pos, "isinstance() argument 2 must be int, float, bool, str, list, dict, tuple or a tuple of those")
}
// Is the type argument of isinstance a form that the checker decides without evaluating it? A union `A | B` or a generic alias such as `list[int]` (ck_isa_bit
// says what it cannot do with them), a name of int, float, bool, str, list, dict, tuple, bytes, bytearray, memoryview, a class of the program or a built-in
// exception, or a tuple display of such names. Everything else is an ordinary value that rt_f3_isinstance tests at run time.
ck_isa_static :: proc(t: u32) -> bool {
	tn := nodes[t]
	#partial switch tn.kind {
	case .Binary:
		return tn.op == .Bit_Or
	case .Subscript:
		base := nodes[tn.a]
		if base.kind == .Name {
			if base.a == ck_nm.list || base.a == ck_nm.dict || base.a == ck_nm.tuple {
				return true
			}
			switch intern_get(base.a) {
			case "set", "frozenset", "type":
				return true
			}
		}
		return false
	case .Tuple_Display:
		for m in list_get(tn.a) {
			if !ck_isa_static_name(m) {
				return false
			}
		}
		return true
	}
	return ck_isa_static_name(t)
}

ck_isa_static_name :: proc(m: u32) -> bool {
	mn := nodes[m]
	if mn.kind != .Name {
		return false
	}
	#partial switch Name_Id(mn.a) {
	case .Int, .Float, .Bool, .Str:
		return true
	}
	if mn.a == ck_nm.list || mn.a == ck_nm.dict || mn.a == ck_nm.tuple {
		return true
	}
	switch intern_get(mn.a) {
	case "bytes", "bytearray", "memoryview", "complex":
		return true
	case "object":
		return true
	}
	if class_id, _ := ck_name_class(m); class_id >= 0 {
		return true
	}
	sym, found := ck_lookup_opt(mn.a, ld_pos_is_lib_or_tp(mn.pos), mn.pos)
	if !found {
		if ld_pos_is_lib_or_tp(mn.pos) {
			return false
		}
		sym = ck_lookup(mn.a, mn.pos)
	}
	return symbols[sym].kind == .Builtin && symbols[sym].builtin == .Exc_Class
}

// The member nodes of an isinstance type argument: the elements of a tuple display, or the leaves
// of a PEP 604 `A | B` union; any other expression is one member.
ck_isa_collect :: proc(t: u32, out: ^[dynamic]u32) {
	nd := nodes[t]
	if nd.kind == .Binary && nd.op == .Bit_Or {
		ck_isa_collect(nd.a, out)
		ck_isa_collect(nd.b, out)
		return
	}
	append(out, t)
}

// isinstance(x, T): the kind mask goes to Call.d; Call.e says whether the answer is a constant.
ck_isinstance :: proc(n: u32) -> Type_Id {
	nd := nodes[n]
	args := ck_args(nd, "isinstance", 2, 2)
	xt := ck_expr(args[0], false)
	if !ck_isa_static(args[1]) {
		// a computed type argument (a variable, type(x), a nested tuple, a literal that is not a type): an ordinary value, tested at run time
		ck_expr(args[1], false)
		nodes[n].d = ISA_DYN
		nodes[n].e = 0
		return TY_BOOL
	}
	members: [dynamic]u32
	if nodes[args[1]].kind == .Tuple_Display {
		members = make([dynamic]u32, 0, 4, context.temp_allocator)
		for member in list_get(nodes[args[1]].a) {
			append(&members, member)
		}
	} else {
		ck_isa_collect(args[1], &members)
	}
	mask: u32
	for member in members {
		mask |= ck_isa_bit(member)
	}
	nodes[args[1]].type = TY_INVALID
	nodes[n].d = mask
	nodes[n].e = 0
	if mask & ISA_OBJECT != 0 {
		nodes[n].e = 1 // every value is an instance of object
		return TY_BOOL
	}
	if xt != TY_INVALID && types[xt].kind == .Instance {
		hit := false
		for member in members {
			if nodes[member].kind == .Name && nodes[member].c != 0 && nodes[member].c - 1 == types[xt].a {
				hit = true
			}
		}
		nodes[n].e = 1 if hit else 2
		return TY_BOOL
	}
	have: u32
	known := true
	switch xt {
	case TY_INT:
		have = ISA_INT
	case TY_BOOL:
		have = ISA_BOOL | ISA_INT
	case TY_FLOAT:
		have = ISA_FLOAT
	case TY_STR:
		have = ISA_STR
	case TY_NONE:
		have = ISA_NONE
	case TY_LIST:
		have = ISA_LIST
	case TY_DICT:
		have = ISA_DICT
	case TY_TUPLE:
		have = ISA_TUPLE
	case:
		known = false
	}
	if known {
		nodes[n].e = 1 if have & mask != 0 else 2
	}
	return TY_BOOL
}

// A generator expression may only be the sole argument of sum/list/tuple/min/max: with other arguments say so.
ck_gen_args_check :: proc(nd: Node) {
	args := list_get(nd.b)
	if len(args) > 1 {
		for arg in args {
			if nodes[arg].kind == .Gen_Exp {
				fatal(nodes[arg].pos, "a generator expression is only supported as the sole argument of sum(), min(), max(), any(), all(), list(), tuple(), set(), frozenset() or sorted(), with no other positional argument")
			}
		}
	}
}

ck_builtin_call :: proc(n: u32, b: Builtin, name: string) -> Type_Id {
	nd := nodes[n]
	if b == .Sum || b == .List || b == .Tuple || b == .Min || b == .Max || b == .Sorted || b == .Set || b == .Frozenset {
		ck_gen_args_check(nd)
	}
	#partial switch b {
	case .None:
		fatal(nd.pos, "internal error: not a builtin")
	case .Print:
		return ck_print(nd)
	case .Hasattr, .Getattr, .Setattr, .Delattr:
		return ck_attr_builtin(n, b, name)
	case .Globals:
		if ld_pos_is_lib_or_tp(nd.pos) {
			ck_args(nd, name, 0, 0)
			ck_mark_eval_globals()
			return TY_DICT
		}
		fatal(nd.pos, "globals() is only supported as globals()[name]")
	case .Range:
		// range(...) anywhere else is a range value (type Value): the call arguments are checked as for a loop
		ck_range_call(n)
		nodes[n].type = TY_VALUE
		return TY_VALUE
	case .Dict:
		dict_args := list_get(nd.b)
		if len(dict_args) > 1 {
			fatal(nd.pos, "dict expected at most 1 argument, got %d", len(dict_args))
		}
		for a in dict_args {
			ck_expr_view(a, true)
		}
		dkws := list_get(nd.c)
		for k := 0; k + 1 < len(dkws); k += 2 {
			ck_expr_view(dkws[k + 1], true)
		}
		return TY_VALUE
	case .Map:
		if nd.c != 0 {
			fatal(nd.pos, "map() takes no keyword arguments")
		}
		map_args := list_get(nd.b)
		if len(map_args) < 2 {
			fatal(nd.pos, "map() must have at least two arguments.")
		}
		for a in map_args {
			ck_expr_view(a, true)
		}
		return TY_VALUE
	case .Filter:
		if nd.c != 0 {
			fatal(nd.pos, "filter() takes no keyword arguments")
		}
		flt_args := list_get(nd.b)
		if len(flt_args) != 2 {
			fatal(nd.pos, "filter expected 2 arguments, got %d", len(flt_args))
		}
		for a in flt_args {
			ck_expr_view(a, true)
		}
		return TY_VALUE
	case .Open:
		for a in list_get(nd.b) {
			ck_expr_view(a, true)
		}
		okws := list_get(nd.c)
		for k := 0; k + 1 < len(okws); k += 2 {
			ck_expr_view(okws[k + 1], true)
		}
		return TY_VALUE
	case .Frozendict:
		args := list_get(nd.b)
		if len(args) > 1 {
			fatal(nd.pos, "frozendict() takes at most 1 positional argument (%d given)", len(args))
		}
		for a in args {
			ck_expr(a, false)
		}
		fkws := list_get(nd.c)
		for k := 0; k + 1 < len(fkws); k += 2 {
			ck_expr(fkws[k + 1], false)
		}
		return TY_VALUE
	case .Complex_Cls:
		for a in list_get(nd.b) {
			ck_expr(a, false)
		}
		ckws := list_get(nd.c)
		for k := 0; k + 1 < len(ckws); k += 2 {
			ck_expr(ckws[k + 1], false)
		}
		return TY_COMPLEX
	case .Super_Cls:
		fatal(nd.pos, "super() is only supported inside a method body")
	case .Slice_Cls:
		args := ck_args(nd, name, 1, 3)
		for a in args {
			ck_expr(a, false)
		}
		return TY_VALUE
	case .Sentinel_Cls:
		for a in list_get(nd.b) {
			ck_expr_view(a, true)
		}
		skws := list_get(nd.c)
		for k := 0; k + 1 < len(skws); k += 2 {
			ck_expr_view(skws[k + 1], true)
		}
		return TY_VALUE
	case .Vars:
		if !ld_pos_is_lib_or_tp(nd.pos) {
			fatal(nd.pos, "the builtin 'vars' is not supported yet")
		}
		args := ck_args(nd, name, 1, 1)
		ck_expr(args[0], false)
		return TY_VALUE
	case .Eval, .Exec, .Compile, .Dunder_Import:
		eargs := list_get(nd.b)
		for a in eargs {
			ck_expr_view(a, true)
		}
		ekws := list_get(nd.c)
		for k := 0; k + 1 < len(ekws); k += 2 {
			ck_expr_view(ekws[k + 1], true)
		}
		if b == .Eval || b == .Exec {
			ck_eval_used = true
			needs_glob := len(eargs) < 2 || nd.c != 0
			if !needs_glob {
				gt := nodes[eargs[1]].type
				in_lib := source_is_combined && ld_in_lib(path_at(nd.pos))
				if gt == TY_NONE || (!in_lib && (gt == TY_VALUE || gt == TY_INVALID)) {
					needs_glob = true
				}
			}
			if needs_glob {
				ck_mark_eval_globals()
			}
		}
		return TY_VALUE
	case .Object_Cls:
		if nd.c != 0 {
			fatal(nd.pos, "object() takes no keyword arguments")
		}
		for a in list_get(nd.b) {
			ck_expr_view(a, true)
		}
		return TY_VALUE
	case .Type:
		if nd.c != 0 && len(list_get(nd.b)) == 3 {
			// type(name, bases, namespace, **keywords): the keywords go to __init_subclass__
			for a in list_get(nd.b) {
				ck_expr(a, false)
			}
			ck_kw_values(nd)
			return TY_VALUE
		}
		targs := ck_args(nd, name, 1, 3)
		if len(targs) == 2 {
			fatal(nd.pos, "type() takes 1 or 3 arguments")
		}
		if len(targs) == 3 {
			// type(name, bases, namespace): a class created at run time (runtime/rt_cls.inc)
			for a in targs {
				ck_expr(a, false)
			}
			return TY_VALUE
		}
		_ = ck_expr_view(targs[0], true)
		return TY_VALUE
	case .Issubclass:
		sargs := ck_args(nd, name, 2, 2)
		ck_expr(sargs[0], false)
		if nodes[sargs[1]].kind == .Name && intern_get(nodes[sargs[1]].a) == "object" {
			// issubclass(c, object): true for every class (rt_issubclass(c, c) checks that c is one); `object` is no value here
			nodes[sargs[1]].type = TY_INVALID
			nodes[n].d = 1
			return TY_BOOL
		}
		ck_expr(sargs[1], false)
		return TY_BOOL
	case .Len:
		args := ck_args(nd, name, 1, 1)
		if ck_is_sys_argv(args[0]) {
			ck_argv_allowed = args[0]
		}
		arg_type := ck_expr_view(args[0], true)
		if arg_type == TY_INVALID {
			return TY_INT
		}
		#partial switch types[arg_type].kind {
		case .Str, .List, .Dict, .Tuple, .Value:
			return TY_INT
		}
		if !ck_strict {
			return TY_INT
		}
		return ck_terr_py(nodes[args[0]].pos, "TypeError", fmt.aprintf("object of type '%s' has no len()", ck_pyname(arg_type)), "len() is only supported for str, list, dict, tuple and values of unknown type (got %s)", type_name(arg_type))
	case .Abs:
		args := ck_args(nd, name, 1, 1)
		arg_type := ck_expr(args[0], false)
		if arg_type == TY_INVALID {
			return TY_INVALID
		}
		abs_mask := ck_mask(arg_type)
		if abs_mask == 0 {
			if arg_type == TY_COMPLEX {
				return TY_FLOAT
			}
			if types[arg_type].kind == .Value {
				if ld_pos_is_lib_or_tp(nodes[args[0]].pos) || pybridge_enabled {
					return TY_VALUE
				}
				// CPython runs abs() of a number held in a Value: unsupported, also in a specialised copy (not a run-time TypeError)
				return ck_unsupported(nodes[args[0]].pos, "abs() is only supported for int, float and bool (got %s)", type_name(arg_type))
			}
			return ck_terr_py(nodes[args[0]].pos, "TypeError", fmt.aprintf("bad operand type for abs(): '%s'", ck_pyname(arg_type)), "abs() is only supported for int, float and bool (got %s)", type_name(arg_type))
		}
		return type_num(ck_neg_mask(abs_mask))
	case .Min, .Max:
		if nd.c != 0 {
			return ck_minmax_key(n, name)
		}
		args := list_get(nd.b)
		if len(args) < 1 {
			fatal(nd.pos, "%s() needs at least 1 argument", name)
		}
		if len(args) == 1 {
			elem := ck_iterable(args[0], true, name)
			if elem == TY_STR || elem == TY_INT || elem == TY_INVALID {
				return elem
			}
			return TY_VALUE
		}
		first := ck_expr(args[0], false)
		result := first
		for arg in args[1:] {
			arg_type := ck_expr(arg, false)
			if result == TY_INVALID || arg_type == TY_INVALID {
				result = TY_INVALID
				continue
			}
			joined, joinable := ck_join(result, arg_type)
			if !joinable && (arg_type == TY_VALUE || result == TY_VALUE) {
				// an argument of unknown type: the runtime compares by tag and raises CPython's TypeError with the real type names
				joined, joinable = TY_VALUE, true
			}
			if !joinable {
				return ck_terr_py(nodes[arg].pos, "TypeError", fmt.aprintf("'%s' not supported between instances of '%s' and '%s'", "<" if name == "min" else ">", ck_pyname(arg_type), ck_pyname(result)), "%s() arguments must all have the same type (got %s and %s): mixed arguments are rejected because the result type would depend on the values", name, type_name(result), type_name(arg_type))
			}
			result = joined
		}
		if result != TY_INVALID && !ck_is_num(result) && result != TY_STR && result != TY_VALUE {
			return ck_unsupported(nodes[args[0]].pos, "%s() is only supported for int, float, bool and str arguments (got %s)", name, type_name(result))
		}
		return result
	case .Int, .Float:
		if b == .Int && (len(list_get(nd.b)) == 2 || nd.c != 0) {
			args := list_get(nd.b)
			kws := list_get(nd.c)
			base_arg: u32 = 0
			if len(kws) == 0 && len(args) == 2 {
				base_arg = args[1]
			} else if len(args) == 1 && len(kws) == 2 && intern_get(kws[0]) == "base" {
				base_arg = kws[1]
			} else {
				fatal(nd.pos, "%s() does not take those keyword arguments", name)
			}
			ck_expr(args[0], false)
			bt := ck_expr(base_arg, false)
			if bt != TY_INVALID && types[bt].kind != .Int && types[bt].kind != .Bool && types[bt].kind != .Value {
				ck_terr_py(nodes[base_arg].pos, "TypeError", fmt.aprintf("'%s' object cannot be interpreted as an integer", ck_pyname(bt)), "int() base must be int (got %s)", type_name(bt))
			}
			return TY_INT
		}
		args := ck_args(nd, name, 1, 1)
		arg_type := ck_expr(args[0], false)
		if arg_type != TY_INVALID {
			if arg_type == TY_STR {
				if !ck_ascii_literal(args[0]) && !ld_pos_is_lib_or_tp(nd.pos) {
					ck_unsupported(nodes[args[0]].pos, "%s() of a str is only supported for an ASCII string literal (not a variable or expression)", name)
				}
			} else if !ck_is_num(arg_type) {
				// a Value is converted by the class `int` / `float` at run time (a str, a number, an object with __int__ / __index__ / __float__)
				if types[arg_type].kind != .Value {
					ck_terr_py(nodes[args[0]].pos, "TypeError", fmt.aprintf("int() argument must be a string, a bytes-like object or a real number, not '%s'" if b == .Int else "float() argument must be a string or a real number, not '%s'", ck_pyname(arg_type)), "%s() is only supported for int, float, bool and str literals (got %s)", name, type_name(arg_type))
				}
			}
		}
		return TY_INT if b == .Int else TY_FLOAT
	case .Str:
		if len(list_get(nd.b)) > 1 || nd.c != 0 {
			ck_codec_args(nd, name, 3)
			nodes[n].e = 1
			return TY_STR
		}
		args := ck_args(nd, name, 1, 1)
		ck_expr_view(args[0], true)
		return TY_STR
	case .Bool:
		args := ck_args(nd, name, 1, 1)
		ck_expr_view(args[0], true)
		return TY_BOOL
	case .Repr:
		args := ck_args(nd, name, 1, 1)
		ck_expr_view(args[0], true)
		return TY_STR
	case .Isinstance:
		return ck_isinstance(n)
	case .Format:
		return ck_format_call(nd, name)
	case .Unpack:
		args := ck_args(nd, name, 3, 3)
		a0 := nodes[args[0]]
		if a0.kind == .Call && nodes[a0.a].kind == .Name && nodes[a0.a].a == u32(Name_Id.Range) {
			ck_iterable(args[0], true, name)
		} else {
			ck_expr_view(args[0], true)
		}
		ck_expr(args[1], false)
		ck_expr(args[2], false)
		return TY_LIST
	case .List, .Tuple:
		args := ck_args(nd, name, 0, 1)
		if len(args) == 1 {
			ck_iterable(args[0], true, name)
		}
		return TY_LIST if b == .List else TY_TUPLE
	case .Set, .Frozenset:
		args := ck_args(nd, name, 0, 1)
		if len(args) == 1 {
			ck_iterable(args[0], true, name)
		}
		return TY_SET
	case .Bytes_Lit:
		args := ck_args(nd, name, 1, 1)
		ck_expr(args[0], false)
		return TY_VALUE
	case .Bytes, .Bytearray:
		ck_codec_args(nd, name, 3)
		return TY_VALUE
	case .Memoryview:
		args := ck_args(nd, name, 1, 1)
		ck_expr(args[0], false)
		return TY_VALUE
	case .Misc_Fn:
		return ck_misc_builtin(nd, name)
	case .Sum:
		args := list_get(nd.b)
		kws := list_get(nd.c)
		start_node: u32 = 0
		if len(args) < 1 {
			fatal(nd.pos, "sum() takes at least 1 positional argument (0 given)")
		}
		if len(args) > 2 {
			fatal(nd.pos, "sum() takes at most 2 arguments (%d given)", len(args))
		}
		if len(args) == 2 {
			start_node = args[1]
		}
		for k := 0; k + 1 < len(kws); k += 2 {
			if intern_get(kws[k]) != "start" {
				fatal(nd.pos, "sum() got an unexpected keyword argument '%s'", intern_get(kws[k]))
			}
			if start_node != 0 {
				fatal(nd.pos, "argument for sum() given by name ('start') and position (2)")
			}
			start_node = kws[k + 1]
		}
		ck_iterable(args[0], true, name)
		if start_node != 0 {
			ck_expr(start_node, false)
		}
		return TY_VALUE
	case .Sorted:
		return ck_sorted(n)
	case .Any, .All:
		args := ck_args(nd, name, 1, 1)
		ck_iterable(args[0], true, name)
		return TY_BOOL
	case .Closure:
		args := ck_args(nd, name, 4, 4)
		for arg in args {
			ck_expr(arg, false)
		}
		return TY_VALUE
	case .Cell:
		ck_args(nd, name, 0, 0)
		return TY_LIST
	case .Yield, .Yield_From, .Await:
		args := ck_args(nd, name, 1, 1)
		ck_expr_view(args[0], b == .Yield_From)
		return TY_VALUE
	case .Cell_Get, .Cell_Del, .Cell_Set:
		args := ck_args(nd, name, 2, 2)
		for arg in args {
			ck_expr(arg, false)
		}
		if b == .Cell_Get && ck_cbody_ns_sym != 0 && len(ck_comp_vars) == 0 && nodes[args[1]].kind == .Str_Lit {
			label := intern_get(nodes[args[1]].a)
			if len(label) > 1 && label[0] == 'f' && !ck_has_prefix(label[1:], "__canopy_") {
				nodes[n].flags += {.Cls_Ns_Lookup}
			}
		}
		return TY_VALUE
	case .Cls_Prepare:
		for a in list_get(nd.b) {
			ck_expr(a, false)
		}
		if nd.c != 0 {
			ck_kw_values(nd)
		}
		return TY_VALUE
	case .Cls_Ns_Req:
		args := ck_args(nd, name, 2, 2)
		for a in args {
			ck_expr(a, false)
		}
		return TY_VALUE
	case .Cls_Ns_Set:
		args := ck_args(nd, name, 3, 3)
		for a in args {
			ck_expr(a, false)
		}
		return TY_VALUE
	case .Mod_New:
		args := ck_args(nd, name, 1, 4)
		for a in args {
			ck_expr(a, false)
		}
		return TY_VALUE
	case .Cls_Set_Names:
		args := ck_args(nd, name, 1, 1)
		ck_expr(args[0], false)
		return TY_NONE
	case .Mod_Set:
		args := ck_args(nd, name, 3, 3)
		ck_expr(args[0], false)
		ck_expr(args[1], false)
		ck_expr(args[2], false)
		return TY_NONE
	case .Mod_Star:
		args := ck_args(nd, name, 2, 2)
		ck_expr(args[0], false)
		ck_expr(args[1], false)
		return TY_NONE
	case .Mod_Star_Get:
		args := ck_args(nd, name, 2, 64)
		for a in args {
			ck_expr(a, false)
		}
		return TY_VALUE
	case .Aiter:
		args := ck_args(nd, name, 1, 1)
		ck_expr(args[0], false)
		return TY_VALUE
	case .Anext:
		args := ck_args(nd, name, 1, 2)
		for a in args {
			ck_expr(a, false)
		}
		return TY_VALUE
	case .Next, .Iter:
		args := ck_args(nd, name, 1, 2)
		for arg in args {
			ck_expr_view(arg, b == .Iter)
		}
		return TY_VALUE
	case .With_Fn:
		args := ck_args(nd, name, 1, 4)
		for arg in args {
			ck_expr(arg, false)
		}
		return TY_BOOL if name == "__canopy_with_exit" else TY_VALUE
	case .Pybridge_Fn:
		args := ck_args(nd, name, 1, 3)
		for arg in args {
			ck_expr(arg, false)
		}
		return TY_VALUE
	case .Property:
		args := list_get(nd.b)
		if len(args) > 4 {
			fatal(nd.pos, "property() takes at most 4 arguments (%d given)", len(args))
		}
		seen: [4]bool
		for arg, i in args {
			ck_expr(arg, false)
			seen[i] = true
		}
		kw := list_get(nd.c)
		for k := 0; k + 1 < len(kw); k += 2 {
			kn := intern_get(kw[k])
			slot := -1
			switch kn {
			case "fget": slot = 0
			case "fset": slot = 1
			case "fdel": slot = 2
			case "doc": slot = 3
			case: fatal(nd.pos, "'%s' is an invalid keyword argument for property()", kn)
			}
			if seen[slot] {
				fatal(nd.pos, "argument for property() given by name ('%s') and position (%d)", kn, slot + 1)
			}
			seen[slot] = true
			ck_expr(kw[k + 1], false)
		}
		return TY_VALUE
	case .Classmethod, .Staticmethod:
		args := ck_args(nd, name, 1, 1)
		ck_expr(args[0], false)
		return TY_VALUE
	case .Enumerate, .Zip, .Reversed:
		// used as a value (not consumed by a loop): the call makes an iterator object, a Value
		ck_iter_call(n)
		nodes[n].type = TY_VALUE
		return TY_VALUE
	case .Exc_Class:
		if nd.c != 0 {
			if name != "ImportError" && name != "ModuleNotFoundError" && name != "NameError" && name != "AttributeError" {
				fatal(nd.pos, "%s() does not take keyword arguments", name)
			}
			kws := list_get(nd.c)
			for k := 0; k + 1 < len(kws); k += 2 {
				if kws[k] == 0 {
					fatal(nd.pos, "%s() does not support **kwargs unpacking", name)
				}
				kn := intern_get(kws[k])
				if name == "NameError" {
					if kn != "name" {
						fatal(nd.pos, "'%s' is an invalid keyword argument for %s()", kn, name)
					}
				} else if name == "AttributeError" {
					if kn != "name" && kn != "obj" {
						fatal(nd.pos, "'%s' is an invalid keyword argument for %s()", kn, name)
					}
				} else {
					if kn != "name" && kn != "path" && kn != "name_from" {
						fatal(nd.pos, "'%s' is an invalid keyword argument for %s()", kn, name)
					}
				}
				ck_expr(kws[k + 1], false)
			}
		}
		for arg in list_get(nd.b) {
			ck_expr(arg, false)
		}
		return TY_VALUE
	case .Cur_Exc:
		return TY_VALUE
	case .Ord:
		args := ck_args(nd, name, 1, 1)
		arg_type := ck_expr(args[0], false)
		if arg_type != TY_INVALID && arg_type != TY_STR && arg_type != TY_VALUE {
			ord_name := ck_static_type_name(arg_type)
			if ord_name == "" {
				ord_name = ck_pyname(arg_type)
			}
			return ck_terr(nodes[args[0]].pos, "ord() expected string of length 1, but %s found", ord_name)
		}
		return TY_INT
	case .Chr:
		args := ck_args(nd, name, 1, 1)
		arg_type := ck_expr(args[0], false)
		if arg_type != TY_INVALID && arg_type != TY_VALUE && !ck_is_index(arg_type) {
			return ck_terr_py(nodes[args[0]].pos, "TypeError", fmt.aprintf("'%s' object cannot be interpreted as an integer", ck_pyname(arg_type)), "chr() argument must be an int (got %s)", type_name(arg_type))
		}
		return TY_STR
	}
	fatal(nd.pos, "internal error: unhandled builtin")
}

ck_print :: proc(nd: Node) -> Type_Id {
	for arg in list_get(nd.b) {
		if nodes[arg].kind == .Starred {
			// `*xs`: the operand is checked, the Starred node itself is never an expression value
			ck_expr_view(nodes[arg].a, true)
			nodes[arg].type = TY_VALUE
		} else {
			ck_expr_view(arg, true)
		}
	}
	kws := list_get(nd.c)
	seen_sep := false
	seen_end := false
	for i := 0; i + 1 < len(kws); i += 2 {
		kw := kws[i]
		value := kws[i + 1]
		#partial switch Name_Id(kw) {
		case .Sep:
			if seen_sep {
				fatal(nd.pos, "print() keyword argument 'sep' is given twice")
			}
			seen_sep = true
		case .End:
			if seen_end {
				fatal(nd.pos, "print() keyword argument 'end' is given twice")
			}
			seen_end = true
		case:
			if intern_get(kw) == "file" {
				ck_expr_view(value, true) // file=f: any value; None is stdout, else its write method is called (rt_print_file)
				continue
			}
			if intern_get(kw) == "flush" {
				ck_expr_view(value, true)
				continue
			}
			fatal(nodes[value].pos, "print() does not support the keyword argument '%s': only 'sep', 'end', 'file' and 'flush' are supported", intern_get(kw))
		}
		value_type := ck_expr(value, false)
		if value_type != TY_STR && nodes[value].kind != .None_Lit && !(value_type == TY_VALUE && ld_pos_is_lib_or_tp(nd.pos)) {
			fatal(nodes[value].pos, "the keyword argument '%s' of print() must be a str or the literal None (got %s)", intern_get(kw), type_name(value_type))
		}
	}
	return TY_NONE
}

// The iterable of a `for` / comprehension / list() ...: range(stop), range(start, stop) or range(start, stop, step).
// Every argument is an int or a Value (unboxed with a check by the emitter).
ck_range_call :: proc(it: u32) {
	call := nodes[it]
	if call.c != 0 {
		fatal(call.pos, "range() does not take keyword arguments")
	}
	args := list_get(call.b)
	if len(args) < 1 || len(args) > 3 {
		fatal(call.pos, "range() takes 1 to 3 arguments but %d were given", len(args))
	}
	for arg in args {
		arg_type := ck_expr(arg, false)
		num_int := types[arg_type].kind == .Num && (ck_is_index(arg_type) || (types[arg_type].a & NUM_INT) != 0)
		if arg_type != TY_INT && arg_type != TY_VALUE && arg_type != TY_INVALID && !num_int && !ld_pos_is_lib_or_tp(nodes[arg].pos) {
			ck_unsupported(nodes[arg].pos, "range() arguments must be of type int (got %s); bool and float are not accepted", type_name(arg_type))
		}
	}
	nodes[it].builtin = .Range
	nodes[it].type = TY_INVALID
	nodes[call.a].b, _ = ck_glob_get(u32(Name_Id.Range))
}
