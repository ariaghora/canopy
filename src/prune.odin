package main

import "core:strings"

// ===========================================================================================================
// Stage 3: Sound whole-program dead class-method and dynamic-thunk pruning.
//
// Runs once right after type-checking (at the start of emit_c, after warnings have run so diagnostics are
// unchanged). Uses a fixed-point worklist starting from module top-level statements and globals()-exposed
// bindings to determine:
//   1. Static classes (classes[], cmethods[]):
//      - cmethods[mi].live: whether the C implementation py_<C>_<m> is reachable at all.
//      - cmethods[mi].needs_slot: whether py_<C>_<m> needs a dynamic runtime slot, __thunk, __fn, __pn,
//        __sig, __dflt, GC roots, and rt_class_define registration.
//   2. Function instances (ck_insts[]):
//      - Unreachable instances (such as module-level helpers or thunks referenced only from dead methods)
//        have ck_insts[ii].used cleared to false so neither their body nor their thunk is emitted.
//   3. Runtime classes (__canopy_cbodyN_K from src/rtclass.odin):
//      - Plain undecorated methods whose names cannot be observed by any reachable attribute access,
//        constant/computed getattr/hasattr/setattr/delattr, non-constant __dict__ read, custom metaclass,
//        class decorator, or @abstractmethod override are omitted from the class body's namespace dict and
//        their lifted function/thunk instances become unreachable.
//
// Soundness invariant: 100% CPython 3.15.3 observational equivalence (stdout, stderr, exceptions, exit code).
// ===========================================================================================================

// Statement nodes pruned from module top-level / `__canopy_init_m*` bodies by `prune_program()`.
// Populated from per-module skip sets so `src/emitter.odin` and `src/intrange.odin` omit pruned
// pure-init statements without mutating the AST while preserving exact source order for survivors.
pr_skip_stmts: map[u32]bool

Prune_Mod_Target :: enum {
	Unknown,
	Native_Mod,
	Py_Mod,
}

Prune_Rt_Method :: struct {
	stmt_idx:    int,
	store_idx:   int, // stmt index of `__canopy_nsN["m"] = ...` (-1 for legacy Dict_Display format)
	dict_pair:   int, // key index in legacy return Dict_Display items (-1 for __canopy_nsN format)
	key_name:    u32, // interned method name
	target_inst: int, // ck_insts index of the lifted method's dyn_inst
	is_dunder:   bool,
	is_property: bool, // true if wrapped with `property(...)` (data descriptor observable by setattr/delattr)
	live:        bool,
	prop_stub:   bool, // true if only setattr/delattr can observe this read-only property (`property(None)` stub; fget stays pruned)
	doc_trigger: bool, // true for dataclasses._AutoDocstring.__get__ (only invoked when `.__doc__` is read)
}

Prune_Rt_Class :: struct {
	cbody_inst:     int,
	cls_sym:        u32, // module-level Global symbol bound by K = ..., or 0
	hidden_cls_sym: u32, // __canopy_clsN_K symbol when super() was used, or 0
	ns_param:       u32, // parameter name `__canopy_nsN` (0 for legacy Dict_Display format)
	has_bases:      bool,
	has_unknown_base: bool,
	is_custom_meta: bool,
	has_cls_attr_read: bool, // true if `K.<attr>` was read directly on the class symbol (possible unbound method call)
	defines_init_subclass: bool,
	has_dataclass_deco: bool,
	has_rich_repr_deco: bool,
	in_lib_random:  bool,
	opaque:         bool,
	body_pure:      bool, // true if every non-method stmt in cbody is a pure ns store or pass
	pure_prunable:  bool, // true if the entire class creation can be omitted when `!used`
	site_scanned:   bool, // true once `site_stmts` have been scanned
	used:           bool,
	site_stmts:     [dynamic]u32, // creation stmts (`bases`, `prep`, `cbody()`, `[hidden]`, `K = ...`)
	base_syms:      [dynamic]u32,
	base_rts:       [dynamic]int,
	sub_rts:        [dynamic]int,
	all_insts:      [dynamic]int, // all lifted method/closure insts defined directly in this cbody
	abstract_names: [dynamic]u32,
	methods:        [dynamic]Prune_Rt_Method,
	skip_stmts:     map[int]bool,
	skip_pairs:     map[int]bool,
}

Prune_Mod_Entry :: struct {
	stmt_idx: int,
	key_name: u32,
	val_sym:  u32,
	live:     bool,
}

Prune_Mod_Obj :: struct {
	inst_idx:   int,
	mod_idx:    int,
	if_node:    u32,
	opaque:     bool,
	escaped:    bool, // true if module object itself escapes to an arbitrary reader (beyond write-only __dict__ / sync_mod_obj / targeted mod.attr)
	entries:    [dynamic]Prune_Mod_Entry,
	skip_stmts: map[int]bool,
}

Prune_Cls_Attr :: struct {
	cid:  int,
	attr: u32,
}

// Per-worker discovery log during parallel fixed-point rounds in `prune_program`.
// Workers never mutate shared `Prune_State` slices/maps; discoveries are merged
// deterministically on the main thread at the end of each round.
Prune_Log :: struct {
	insts:                  [dynamic]int,
	meth_live:              [dynamic]u32,
	meth_slot:              [dynamic]u32,
	cls_live:               [dynamic]int,
	cls_escapes:            [dynamic]int,
	cls_all_slots:          [dynamic]int,
	cls_attrs:              [dynamic]Prune_Cls_Attr,
	global_attrs:           [dynamic]u32,
	global_prefixes:        [dynamic]string,
	rt_used:                [dynamic]int,
	rt_opaque:              [dynamic]int,
	rt_hier_opaque:         [dynamic]int,
	rt_cls_attr_read:       [dynamic]int,
	static_hier_slots:      [dynamic]int,
	deferred_syms:          [dynamic]u32,
	slot_tmpls:             [dynamic]int,
	mod_opaque:             [dynamic]int,
	mod_escaped:            [dynamic]int,
	mod_attrs:              [dynamic]Prune_Cls_Attr,
	mod_init_demanded:      [dynamic]int,
	mod_prefix_opaque:      [dynamic]string,
	all_reflection:         bool,
	all_mods_opaque:        bool,
	dataclass_mods_opaque:  bool,
	enum_mods_opaque:       bool,
	computed_read_refl:     bool, // unconstrained getattr/hasattr/dir/__dict__ on unknown Value: only affects already-used/escaping classes
	computed_set_refl:      bool, // unconstrained setattr/delattr on unknown Value: only affects @property / data descriptors of used classes
	has_custom_metaclass:   bool,
	has_user_init_subclass: bool,
	io_wrappers:            bool,
	live_globals_all:       bool,
	sys_modules_dyn:        bool,
	warning_exports:        bool,
	get_ann_eval_str:       bool,
	doc_attr_read:          bool,
}

Prune_State :: struct {
	inst_live:              []bool,
	inst_scanned:           []bool,
	inst_orig_used:         []bool,
	meth_live:              []bool,
	meth_slot:              []bool,
	meth_scanned:           []bool,
	cls_live:               []bool,
	cls_escapes:            []bool,
	cls_all_slots:          []bool,
	cls_dyn_attrs:          map[u64]bool,
	mod_dyn_attrs:          map[u64]bool,
	global_dyn_attrs:       map[u32]bool,
	global_attr_prefixes:   map[string]bool,
	rt_hier_marked:         []bool,
	static_sub_cids:        [][dynamic]int, // static cid -> direct static subclass cids
	all_reflection:         bool,
	all_mods_opaque:        bool,
	dataclass_mods_opaque:  bool,
	enum_mods_opaque:       bool,
	computed_read_refl:     bool,
	computed_set_refl:      bool,
	has_custom_metaclass:   bool,
	has_user_init_subclass: bool,
	live_globals_all:       bool,
	live_globals_propagated: bool,
	sys_modules_dyn:        bool,
	sys_modules_propagated: bool,
	get_ann_eval_str:       bool,
	get_ann_rescanned:      bool,
	doc_attr_read:          bool,
	doc_id:                 u32,
	mod_objs:               [dynamic]Prune_Mod_Obj,
	mod_obj_of_inst:        map[int]int,
	mod_obj_by_mi:          map[int]int,
	rt_classes:             [dynamic]Prune_Rt_Class,
	cbody_of_inst:          map[int]int,
	rt_by_sym:              map[u32]int,
	rt_by_hidden:           map[u32]int,
	rt_by_prep_sym:         map[u32]int, // `__canopy_prepN` sym -> rt_classes idx (for `@runtime_checkable class K:`)
	rt_alias_stmt:          map[u32]int, // top-level `K = __canopy_clsN_K` stmt node -> rt_classes idx
	rt_owner_of_inst:       map[int]int, // lifted method ck_insts idx -> owning rt_classes idx
	rt_deferred_stmt:       map[u32]int, // creation stmt of pure_prunable rt_class -> rt_classes idx
	slot_tmpls_of_sym:      map[u32][dynamic]int, // slot_sym -> ck_tmpls indices
	deferred_closure_stmt:  map[u32]u32, // pure top-level/init stmt -> target global sym
	deferred_by_sym:        map[u32][dynamic]u32, // g_sym -> deferred pure stmt nodes
	deferred_by_mod:        map[int][dynamic]u32, // mod idx -> deferred target global syms defined in that module
	deferred_namedtuple_syms: map[u32]bool, // deferred syms initialized by collections.namedtuple (activated on __subclasses__)
	deferred_sym_live:      map[u32]bool,
	deferred_sym_scanned:   map[u32]bool,
	deferred_import_stmt:   map[u32]int, // pure top-level/init `__canopy_init_mN()` stmt -> target mod idx
	deferred_import_by_mi:  map[int][dynamic]u32, // target mod idx -> deferred import call stmt nodes
	stmt_enclosing_init:    map[u32]int, // deferred stmt -> enclosing `__canopy_init_m*` inst idx (-1 for top_stmts)
	path_to_mi:             map[string]int,
	mod_name_to_mi:         map[string]int,
	init_inst_of_mi:        map[int]int,
	mi_of_init_inst:        map[int]int,
	mod_init_pure:          []bool,
	mod_init_demanded:      []bool,
	mod_init_activated:     []bool,
	mod_opaque_propagated:  []bool,
	rc_alias_syms:          map[u32]bool, // global aliases of `typing.runtime_checkable` (e.g. `typing_extensions.runtime_checkable`)
	gm_alias_syms:          map[u32]bool, // global aliases of `inspect.getmembers` / `getmembers_static`
	warning_exports_marked: bool,
	const_str_lists:        map[u32]u32,  // module-level constant list/tuple of Str_Lit global sym -> list_ref of items
	const_str_globals:      map[u32]u32,  // module-level single-assigned `G = "lit"` (glob==0) sym -> Str_Lit interned id
	mod_global_syms:        map[u32]bool, // module-level globals exclusively holding a ModuleType object
	mod_sym_to_mi:          map[u32]int,  // global sym -> exact ld_modules idx (>=0) or -2 (native module)
	native_opaque_syms:     map[u32]bool, // global syms exclusively holding native CFFI ext/lib/ffi objects
	write_only_mod_dict:    map[u32]bool, // `d = mod.__dict__` Assign nodes where `d` is only ever subscript-stored or deleted (never read/escaped)
	mod_obj_vars:           [16]u32,      // stack-local names known to hold a ModuleType in current function
	mod_obj_var_n:          int,
	self_inst_vars:         [4]u32,       // stack-local names assigned `self.__class__(...)` / `self.__class__.__new__(...)`
	self_inst_var_n:        int,
	changed:                bool,
	in_runtime_checkable:   bool,
	in_functools_wraps:     bool,
	in_functools_upd_wrap:  bool,
	in_inspect_getmembers:  bool,
	in_safe_sys_modules:    bool, // importlib._bootstrap._setup/_load_unlocked, enum.global_enum, dataclasses._process_class
	in_logging_record_dict: bool, // logging.Logger.makeRecord (`rv.__dict__`) and *Style._format (`record.__dict__`)
	in_abc_update_abstract: bool, // abc.update_abstractmethods (only inspects __abstractmethods__ / __isabstractmethod__)
	in_get_parent_path:     bool, // importlib._bootstrap_external._NamespacePath._get_parent_path (only reads 'path'/'__path__')
	in_cffi_global_cache:   bool, // cffi.model.global_cache (only calls getattr(ffi._backend, "new_*_type"))
	in_get_ann_no_eval:     bool, // annotationlib.get_annotations when no live caller passes eval_str
	in_dc_process_class:    bool, // dataclasses._process_class (checks `if not cls.__doc__:` before installing `_auto_docstring`)
	in_doc_copy_fn:         bool, // CPython Lib function-wrapper helpers copying a function's __doc__ (never a dataclass)
	cur_ret_type:           Type_Id,
	cur_rt_cls:             int, // owning rt_classes idx when scanning a runtime class method (-1 otherwise)
	cur_static_cid:         int, // owning static class id when scanning a static class method (-1 otherwise)
	cur_self_name:          u32, // first parameter interned name (`self`/`cls`) of current runtime class method
	mro_loop_name:          u32, // loop var interned name in `for cls in self.__class__.__mro__:`
	mro_loop_rc:            int, // owning rt_classes idx for `mro_loop_sym` (-1 otherwise)
	const_loop_name:        u32, // loop var interned name in `for k in ("a", "b"):`
	const_loop_items:       u32, // list ref of Str_Lit items for `const_loop_sym`
	seq_str_list_sym:       u32, // immediately-preceding `X = ("a", "b")` sym in same straight-line block
	seq_str_list_items:     u32, // list ref of Str_Lit items for `seq_str_list_sym`
	dict_id:                u32,
	modules_id:             u32,
	subclasses_id:          u32,
	init_id:                u32,
	new_id:                 u32,
	init_subclass_id:       u32,
	abstractmethod_id:      u32,
	keys_id:                u32,
	update_id:              u32,
	file_kw_id:             u32,
	write_id:               u32,
	flush_id:               u32,
	send_id:                u32,
	throw_id:               u32,
	close_id:               u32,
	insert_id:              u32,
	io_wrappers_marked:     bool,
	log:                    ^Prune_Log, // non-nil inside parallel scan workers
}

pr_display_text :: proc(name: u32) -> string {
	if dn, known := ld_display_names[name]; known {
		return intern_get(dn)
	}
	return intern_get(name)
}

pr_may_be_user_obj :: proc(t: Type_Id) -> bool {
	if t == TY_INVALID {
		return true
	}
	#partial switch types[t].kind {
	case .Value, .Instance, .Class_Obj, .Invalid:
		return true
	}
	return false
}

pr_type_is_cls_or_inst :: proc(t: Type_Id) -> bool {
	if t == TY_INVALID {
		return false
	}
	k := types[t].kind
	return k == .Instance || k == .Class_Obj
}

pr_node_inst_cid :: proc(n: u32) -> (int, bool) {
	if n == 0 {
		return -1, false
	}
	t := nodes[n].type
	if t == TY_INVALID || types[t].kind != .Instance {
		return -1, false
	}
	return int(types[t].a), true
}

pr_node_static_cls_cid :: proc(n: u32) -> (int, bool) {
	if n == 0 {
		return -1, false
	}
	t := nodes[n].type
	if !pr_type_is_cls_or_inst(t) {
		return -1, false
	}
	return int(types[t].a), true
}

pr_is_non_dyn_instance :: proc(n: u32) -> bool {
	cid, ok := pr_node_inst_cid(n)
	return ok && cid >= 0 && cid < len(classes) && !classes[cid].dyn
}

pr_is_meta_key :: proc(name: u32) -> bool {
	text := intern_get(name)
	switch text {
	case "__module__", "__firstlineno__", "__doc__", "__qualname__", "__static_attributes__", "__slots__":
		return true
	}
	return false
}

// True for dunder methods that may be invoked implicitly by Python runtime operations.
// Serialization/copy/introspection dunders (`__reduce__`, `__copy__`, `__signature__`, etc.)
// are only observed via explicit attribute access or reflection.
pr_is_implicit_dunder :: proc(id: u32) -> bool {
	if !ld_is_implicit_dunder(id) {
		return false
	}
	switch intern_get(id) {
	case "__signature__", "__text_signature__", "__annotate__", "__annotate_func__":
		return false
	}
	return true
}

pr_is_pure_expr :: proc(n: u32) -> bool {
	if n == 0 {
		return true
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit, .Name:
		return true
	case .Unary:
		return (nd.op == .Neg || nd.op == .Pos || nd.op == .Invert) &&
		       (nodes[nd.a].kind == .Int_Lit || nodes[nd.a].kind == .Float_Lit || nodes[nd.a].kind == .Bool_Lit)
	case .Call:
		return nd.builtin == .Bytes_Lit && nd.c == 0 && len(list_get(nd.b)) == 1 && nodes[list_get(nd.b)[0]].kind == .Str_Lit
	case .Tuple_Display:
		for item in list_get(nd.a) {
			if !pr_is_pure_expr(item) {
				return false
			}
		}
		return true
	case .List_Display, .Set_Display:
		for item in list_get(nd.a) {
			if !pr_is_pure_expr(item) {
				return false
			}
		}
		return true
	case .Dict_Display:
		items := list_get(nd.a)
		for i := 0; i + 1 < len(items); i += 2 {
			if is_dict_unpack_key(items[i]) || !pr_is_pure_expr(items[i]) || !pr_is_pure_expr(items[i + 1]) {
				return false
			}
		}
		return true
	}
	return false
}

// Pure expression check inside a runtime class body (`__canopy_cbodyN_K`), additionally allowing
// `__canopy_ns_req(ns, "k")` / `ns["k"]` for keys already stored in `ns` earlier in the class body,
// and `property`/`classmethod`/`staticmethod` over pure class-body expressions.
pr_is_pure_cbody_expr :: proc(n: u32, ns_param: u32, defined_keys: map[u32]bool) -> bool {
	if n == 0 || pr_is_pure_expr(n) {
		return true
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Subscript:
		if nodes[nd.a].kind == .Name && nodes[nd.a].a == ns_param && nodes[nd.b].kind == .Str_Lit {
			return defined_keys[nodes[nd.b].a]
		}
	case .Tuple_Display, .List_Display, .Set_Display:
		for item in list_get(nd.a) {
			if !pr_is_pure_cbody_expr(item, ns_param, defined_keys) {
				return false
			}
		}
		return true
	case .Call:
		args := list_get(nd.b)
		if nd.builtin == .Cls_Ns_Req && nd.c == 0 && len(args) == 2 &&
		   nodes[args[0]].kind == .Name && nodes[args[0]].a == ns_param && nodes[args[1]].kind == .Str_Lit {
			return defined_keys[nodes[args[1]].a]
		}
		if nd.c == 0 && (nd.builtin == .Property || nd.builtin == .Classmethod || nd.builtin == .Staticmethod) {
			for a in args {
				if !pr_is_pure_cbody_expr(a, ns_param, defined_keys) {
					return false
				}
			}
			return len(args) >= 1
		}
	}
	return false
}

pr_is_lib_check_methods :: proc(inst_idx: int) -> bool {
	if !source_is_combined || inst_idx < 0 || inst_idx >= len(ck_insts) {
		return false
	}
	inst := ck_insts[inst_idx]
	pos := nodes[inst.node].pos
	p := path_at(pos)
	if !ld_in_lib(p) || !strings.has_suffix(p, "_collections_abc.py") {
		return false
	}
	tname := nodes[ck_tmpls[inst.tmpl].node].a
	return pr_display_text(tname) == "_check_methods"
}

pr_is_lib_os_get_exports_list :: proc(inst_idx: int) -> bool {
	if !source_is_combined || inst_idx < 0 || inst_idx >= len(ck_insts) {
		return false
	}
	inst := ck_insts[inst_idx]
	p := path_at(nodes[inst.node].pos)
	if !ld_in_lib(p) || !strings.has_suffix(p, "os.py") {
		return false
	}
	return pr_display_text(nodes[ck_tmpls[inst.tmpl].node].a) == "_get_exports_list"
}

pr_is_lib_functools_update_wrapper :: proc(inst_idx: int) -> bool {
	if !source_is_combined || inst_idx < 0 || inst_idx >= len(ck_insts) {
		return false
	}
	inst := ck_insts[inst_idx]
	p := path_at(nodes[inst.node].pos)
	if !ld_in_lib(p) || !strings.has_suffix(p, "functools.py") {
		return false
	}
	return pr_display_text(nodes[ck_tmpls[inst.tmpl].node].a) == "update_wrapper"
}

pr_is_lib_functools_wraps :: proc(inst_idx: int) -> bool {
	if !source_is_combined || inst_idx < 0 || inst_idx >= len(ck_insts) {
		return false
	}
	inst := ck_insts[inst_idx]
	p := path_at(nodes[inst.node].pos)
	if !ld_in_lib(p) || !strings.has_suffix(p, "functools.py") {
		return false
	}
	return pr_display_text(nodes[ck_tmpls[inst.tmpl].node].a) == "wraps"
}

pr_is_lib_runtime_checkable :: proc(inst_idx: int) -> bool {
	if !source_is_combined || inst_idx < 0 || inst_idx >= len(ck_insts) {
		return false
	}
	inst := ck_insts[inst_idx]
	p := path_at(nodes[inst.node].pos)
	if !ld_in_lib(p) || !strings.has_suffix(p, "typing.py") {
		return false
	}
	return pr_display_text(nodes[ck_tmpls[inst.tmpl].node].a) == "runtime_checkable"
}

pr_is_lib_get_annotations :: proc(inst_idx: int) -> bool {
	if !source_is_combined || inst_idx < 0 || inst_idx >= len(ck_insts) {
		return false
	}
	inst := ck_insts[inst_idx]
	p := path_at(nodes[inst.node].pos)
	if !ld_in_lib(p) || !strings.has_suffix(p, "annotationlib.py") {
		return false
	}
	return pr_display_text(nodes[ck_tmpls[inst.tmpl].node].a) == "get_annotations"
}

pr_is_lib_inspect_getmembers :: proc(inst_idx: int) -> bool {
	if !source_is_combined || inst_idx < 0 || inst_idx >= len(ck_insts) {
		return false
	}
	inst := ck_insts[inst_idx]
	p := path_at(nodes[inst.node].pos)
	if !ld_in_lib(p) || !strings.has_suffix(p, "inspect.py") {
		return false
	}
	dn := pr_display_text(nodes[ck_tmpls[inst.tmpl].node].a)
	return dn == "getmembers" || dn == "getmembers_static" || dn == "_getmembers"
}

// True when `inst_idx` is a synthetic `<lambda>` wrapper around builtin `getattr` generated in
// CPython Lib's `inspect.py` (`getmembers` passing `getattr` to `_getmembers`) or `codecs.py`
// (`StreamReader`/`StreamWriter.__getattr__(self, name, getattr=getattr)`), both of which are
// already soundly scoped at their call/receiver sites.
pr_is_scoped_lib_getattr_lambda :: proc(inst_idx: int) -> bool {
	if !source_is_combined || inst_idx < 0 || inst_idx >= len(ck_insts) {
		return false
	}
	inst := ck_insts[inst_idx]
	fn := nodes[inst.node]
	if fn.kind != .Func_Def || intern_get(fn.a) != "<lambda>" {
		return false
	}
	p := path_at(fn.pos)
	if !ld_in_lib(p) || (!strings.has_suffix(p, "inspect.py") && !strings.has_suffix(p, "codecs.py")) {
		return false
	}
	stmts := list_get(fn.c)
	if len(stmts) != 1 || nodes[stmts[0]].kind != .Return {
		return false
	}
	ret_e := nodes[stmts[0]].a
	return ret_e != 0 && nodes[ret_e].kind == .Call && nodes[ret_e].builtin == .Getattr
}

pr_is_lib_random_init_subclass :: proc(pos: u32) -> bool {
	if !source_is_combined {
		return false
	}
	p := path_at(pos)
	return ld_in_lib(p) && strings.has_suffix(p, "random.py")
}

pr_is_lib_known_meta_name :: proc(pos: u32, name: u32) -> bool {
	if !source_is_combined || !ld_in_lib(path_at(pos)) {
		return false
	}
	text := pr_display_text(name)
	return text == "ABCMeta" || text == "_DeprecateByteStringMeta"
}

pr_is_lib_meta_def :: proc(pos: u32, cls_name: string) -> bool {
	if !source_is_combined {
		return false
	}
	p := path_at(pos)
	if !ld_in_lib(p) {
		return false
	}
	if cls_name == "ABCMeta" && strings.has_suffix(p, "abc.py") {
		return true
	}
	if cls_name == "_DeprecateByteStringMeta" && strings.has_suffix(p, "_collections_abc.py") {
		return true
	}
	return false
}

pr_mod_of_pos :: proc(st: ^Prune_State, pos: u32) -> int {
	if !source_is_combined || len(ld_modules) == 0 {
		return 0
	}
	if mi, ok := st.path_to_mi[path_at(pos)]; ok {
		return mi
	}
	return 0
}

pr_is_sys_expr :: proc(n: u32) -> bool {
	if n == 0 {
		return false
	}
	nd := nodes[n]
	if nd.kind != .Name {
		return false
	}
	txt := intern_get(nd.a)
	if txt == "sys" || txt == "__canopy_natmod_sys" {
		return true
	}
	if nd.b != 0 && symbols[nd.b].kind == .Global && pr_display_text(nd.a) == "sys" {
		return true
	}
	return false
}

pr_is_sys_modules_expr :: proc(n: u32) -> bool {
	if n == 0 {
		return false
	}
	nd := nodes[n]
	return nd.kind == .Attribute && intern_get(nd.b) == "modules" && pr_is_sys_expr(nd.a)
}

pr_resolve_const_mod_name :: proc(st: ^Prune_State, arg: u32, pos: u32) -> (string, bool) {
	if arg == 0 {
		return "", false
	}
	an := nodes[arg]
	if an.kind == .Str_Lit {
		return intern_get(an.a), true
	}
	if an.kind == .Name {
		if an.a == u32(Name_Id.Dunder_Name) || intern_get(an.a) == "__name__" {
			mi := pr_mod_of_pos(st, pos)
			if mi >= 0 && mi < len(ld_modules) {
				nm := ld_modules[mi].shown_name if ld_modules[mi].shown_name != "" else ld_modules[mi].name_text
				if nm != "" {
					return nm, true
				}
			}
		}
		if an.b != 0 && st != nil {
			if cs, ok := st.const_str_globals[an.b]; ok {
				return intern_get(cs), true
			}
		}
	}
	return "", false
}

pr_lookup_mod_by_name :: proc(st: ^Prune_State, name: string) -> (int, Prune_Mod_Target) {
	if name == "" {
		return -1, .Unknown
	}
	if st != nil {
		if mi, ok := st.mod_name_to_mi[name]; ok {
			return mi, .Py_Mod
		}
	}
	if native_module_known(name) {
		return -2, .Native_Mod
	}
	return -1, .Unknown
}

pr_resolve_mod_idx :: proc(st: ^Prune_State, obj: u32, pos: u32) -> (int, Prune_Mod_Target) {
	if obj == 0 {
		return -1, .Unknown
	}
	on := nodes[obj]
	if on.kind == .Name {
		txt := intern_get(on.a)
		if strings.has_prefix(txt, "__canopy_natmod_") {
			return -2, .Native_Mod
		}
		if on.b == 0 {
			if txt == "sys" {
				return -2, .Native_Mod
			}
			if alias, is_alias := ck_mod_aliases[on.a]; is_alias && alias.kind != .None {
				return -2, .Native_Mod
			}
		} else {
			if st != nil {
				if mi, known := st.mod_sym_to_mi[on.b]; known {
					if mi == -2 {
						return -2, .Native_Mod
					}
					if mi >= 0 {
						return mi, .Py_Mod
					}
				}
			}
			if symbols[on.b].kind == .Global {
				if native_module_known(pr_display_text(on.a)) {
					return -2, .Native_Mod
				}
				if alias, is_alias := ck_mod_aliases[on.a]; is_alias && alias.kind != .None {
					return -2, .Native_Mod
				}
			}
		}
	} else if on.kind == .Call {
		if nodes[on.a].kind == .Name {
			txt := intern_get(nodes[on.a].a)
			if mi, ok := pr_parse_getmod_idx(txt); ok {
				return mi, .Py_Mod
			}
			dtxt := pr_display_text(nodes[on.a].a)
			if dtxt == "__import__" || dtxt == "import_module" || dtxt == "__canopy_mkmod" {
				args := list_get(on.b)
				if len(args) >= 1 {
					if mname, ok := pr_resolve_const_mod_name(st, args[0], on.pos); ok {
						// For single-arg `__import__("a.b")` without non-empty fromlist, Python returns `"a"`.
						if dtxt == "__import__" && len(args) < 4 && on.c == 0 {
							if dot := strings.index_byte(mname, '.'); dot > 0 {
								mname = mname[:dot]
							}
						}
						return pr_lookup_mod_by_name(st, mname)
					}
				}
			}
		} else if nodes[on.a].kind == .Attribute {
			at := intern_get(nodes[on.a].b)
			if at == "import_module" {
				args := list_get(on.b)
				if len(args) == 1 && on.c == 0 {
					if mname, ok := pr_resolve_const_mod_name(st, args[0], on.pos); ok {
						return pr_lookup_mod_by_name(st, mname)
					}
				}
			} else if at == "get" && pr_is_sys_modules_expr(nodes[on.a].a) {
				args := list_get(on.b)
				if len(args) >= 1 {
					if mname, ok := pr_resolve_const_mod_name(st, args[0], on.pos); ok {
						return pr_lookup_mod_by_name(st, mname)
					}
				}
			}
		}
	} else if on.kind == .Subscript && pr_is_sys_modules_expr(on.a) {
		if mname, ok := pr_resolve_const_mod_name(st, on.b, on.pos); ok {
			return pr_lookup_mod_by_name(st, mname)
		}
	}
	return -1, .Unknown
}

// Validates that `s` is a simple, provably valid regular expression pattern that cannot raise
// `re.PatternError` at compile time. Any pattern outside this conservative subset returns false
// so user code with malformed regexes still raises at import time identically to CPython 3.15.3.
pr_is_valid_simple_regex :: proc(s: string) -> bool {
	paren_depth := 0
	in_class := false
	class_start := false
	prev_atom := false
	prev_quant := false
	i := 0
	for i < len(s) {
		c := s[i]
		if in_class {
			if c == '\\' {
				if i + 1 >= len(s) {
					return false
				}
				nx := s[i + 1]
				switch nx {
				case 'd', 'D', 'w', 'W', 's', 'S', 'n', 'r', 't', '\\', '-', ']', '[', '^', '.', '+', '*', '?', '(', ')':
					i += 2
					class_start = false
					continue
				}
				return false
			}
			if c == ']' && !class_start {
				in_class = false
				prev_atom = true
				prev_quant = false
				i += 1
				continue
			}
			if c == '[' {
				return false
			}
			if c == '-' && !class_start && i + 1 < len(s) && s[i + 1] != ']' {
				// Check valid ascending range `lo-hi`.
				lo := s[i - 1]
				hi := s[i + 1]
				if hi == '\\' || lo > hi {
					return false
				}
				i += 2
				class_start = false
				continue
			}
			class_start = false
			i += 1
			continue
		}
		switch c {
		case '\\':
			if i + 1 >= len(s) {
				return false
			}
			nx := s[i + 1]
			switch nx {
			case 'd', 'D', 'w', 'W', 's', 'S', 'b', 'B', 'A', 'Z', 'n', 'r', 't', '\\', '.', '+', '*', '?', '(', ')', '[', ']', '{', '}', '^', '$', '|', '-', '/':
				i += 2
				prev_atom = true
				prev_quant = false
				continue
			}
			return false
		case '[':
			in_class = true
			class_start = true
			if i + 1 < len(s) && s[i + 1] == '^' {
				i += 2
			} else {
				i += 1
			}
			continue
		case ']':
			prev_atom = true
			prev_quant = false
		case '(':
			if i + 1 < len(s) && s[i + 1] == '?' {
				// Only allow simple non-capturing `(?:...)`.
				if i + 2 >= len(s) || s[i + 2] != ':' {
					return false
				}
				i += 3
				paren_depth += 1
				prev_atom = false
				prev_quant = false
				continue
			}
			paren_depth += 1
			prev_atom = false
			prev_quant = false
		case ')':
			if paren_depth <= 0 {
				return false
			}
			paren_depth -= 1
			prev_atom = true
			prev_quant = false
		case '*', '+', '?':
			if !prev_atom || prev_quant {
				return false
			}
			prev_quant = true
			prev_atom = false
		case '{', '}':
			return false
		case '|':
			prev_atom = false
			prev_quant = false
		case:
			prev_atom = true
			prev_quant = false
		}
		i += 1
	}
	return !in_class && paren_depth == 0
}

// Returns the leading non-empty constant string prefix of `n` (e.g. `f"watch_{x}"` -> `"watch_"`).
pr_expr_str_prefix :: proc(n: u32) -> string {
	cur := n
	for cur != 0 {
		nd := nodes[cur]
		if nd.kind == .Str_Lit {
			return intern_get(nd.a)
		}
		if nd.kind == .Binary && nd.op == .Add {
			cur = nd.a
			continue
		}
		break
	}
	return ""
}

pr_mod_var_has :: proc(st: ^Prune_State, name: u32) -> bool {
	for i in 0 ..< st.mod_obj_var_n {
		if st.mod_obj_vars[i] == name {
			return true
		}
	}
	return false
}

pr_mod_var_add :: proc(st: ^Prune_State, name: u32) {
	if name == 0 || pr_mod_var_has(st, name) {
		return
	}
	if st.mod_obj_var_n < len(st.mod_obj_vars) {
		st.mod_obj_vars[st.mod_obj_var_n] = name
		st.mod_obj_var_n += 1
	}
}

pr_mod_var_remove :: proc(st: ^Prune_State, name: u32) {
	for i in 0 ..< st.mod_obj_var_n {
		if st.mod_obj_vars[i] == name {
			st.mod_obj_var_n -= 1
			st.mod_obj_vars[i] = st.mod_obj_vars[st.mod_obj_var_n]
			return
		}
	}
}

pr_self_inst_var_has :: proc(st: ^Prune_State, name: u32) -> bool {
	for i in 0 ..< st.self_inst_var_n {
		if st.self_inst_vars[i] == name {
			return true
		}
	}
	return false
}

pr_self_inst_var_add :: proc(st: ^Prune_State, name: u32) {
	if name == 0 || pr_self_inst_var_has(st, name) {
		return
	}
	if st.self_inst_var_n < len(st.self_inst_vars) {
		st.self_inst_vars[st.self_inst_var_n] = name
		st.self_inst_var_n += 1
	}
}

pr_self_inst_var_remove :: proc(st: ^Prune_State, name: u32) {
	for i in 0 ..< st.self_inst_var_n {
		if st.self_inst_vars[i] == name {
			st.self_inst_var_n -= 1
			st.self_inst_vars[i] = st.self_inst_vars[st.self_inst_var_n]
			return
		}
	}
}

// True when `e` is `self.__class__(...)` or `self.__class__.__new__(...)` inside a runtime class method.
pr_is_self_cls_inst_expr :: proc(st: ^Prune_State, e: u32) -> bool {
	if st.cur_rt_cls < 0 || st.cur_self_name == 0 || e == 0 {
		return false
	}
	nd := nodes[e]
	if nd.kind != .Call {
		return false
	}
	callee := nodes[nd.a]
	if callee.kind == .Attribute && intern_get(callee.b) == "__class__" &&
	   nodes[callee.a].kind == .Name && nodes[callee.a].a == st.cur_self_name {
		return true
	}
	if callee.kind == .Attribute && intern_get(callee.b) == "__new__" &&
	   nodes[callee.a].kind == .Attribute && intern_get(nodes[callee.a].b) == "__class__" &&
	   nodes[nodes[callee.a].a].kind == .Name && nodes[nodes[callee.a].a].a == st.cur_self_name {
		return true
	}
	return false
}

// True when `cond` is `isinstance(x, types.ModuleType)` (or `isinstance(x, ModuleType)` in Lib/site-packages).
pr_is_isinstance_module_type :: proc(cond: u32) -> (u32, bool) {
	if cond == 0 {
		return 0, false
	}
	nd := nodes[cond]
	if nd.kind != .Call || nd.builtin != .Isinstance || nd.c != 0 {
		return 0, false
	}
	args := list_get(nd.b)
	if len(args) != 2 || nodes[args[0]].kind != .Name {
		return 0, false
	}
	p := path_at(nd.pos)
	if !source_is_combined || (!ld_in_lib(p) && !strings.contains(p, "site-packages")) {
		return 0, false
	}
	t2 := nodes[args[1]]
	if t2.kind == .Attribute && intern_get(t2.b) == "ModuleType" {
		return nodes[args[0]].a, true
	}
	if t2.kind == .Name && pr_display_text(t2.a) == "ModuleType" {
		return nodes[args[0]].a, true
	}
	return 0, false
}

// True when `n` is a known module object expression (`__canopy_m`, `__canopy_natmod_*`, `__canopy_modobj_*`, `__canopy_getmod_*()`).
pr_is_module_obj_expr :: proc(st: ^Prune_State, n: u32) -> bool {
	if n == 0 {
		return false
	}
	nd := nodes[n]
	if nd.kind == .Name {
		txt := intern_get(nd.a)
		if txt == "__canopy_m" || strings.has_prefix(txt, "__canopy_natmod_") || strings.has_prefix(txt, "__canopy_modobj_") {
			return true
		}
		if nd.b == 0 {
			if txt == "sys" {
				return true
			}
			if _, is_alias := ck_mod_aliases[nd.a]; is_alias {
				return true
			}
		} else {
			if symbols[nd.b].kind == .Global {
				if native_module_known(pr_display_text(nd.a)) {
					return true
				}
				if _, is_alias := ck_mod_aliases[nd.a]; is_alias {
					return true
				}
				if st != nil && st.mod_global_syms[nd.b] {
					return true
				}
			}
		}
		if st != nil && pr_mod_var_has(st, nd.a) {
			return true
		}
	}
	if nd.kind == .Call {
		if nodes[nd.a].kind == .Name {
			txt := pr_display_text(nodes[nd.a].a)
			if strings.has_prefix(txt, "__canopy_getmod_") || txt == "__canopy_mkmod" || txt == "import_module" || txt == "__import__" {
				return true
			}
		} else if nodes[nd.a].kind == .Attribute {
			at := intern_get(nodes[nd.a].b)
			if at == "import_module" {
				return true
			}
			// `sys.modules.get(...)` returns a module or None, never a user class.
			if at == "get" && nodes[nodes[nd.a].a].kind == .Attribute && intern_get(nodes[nodes[nd.a].a].b) == "modules" {
				return true
			}
		}
	}
	if nd.kind == .Subscript && nodes[nd.a].kind == .Attribute && intern_get(nodes[nd.a].b) == "modules" {
		return true
	}
	return false
}

// True when an `eval`/`exec` call is a known safe CPython stdlib template code generator
// that executes generated class/method boilerplate in a fresh dict without reflecting on unrelated classes.
pr_is_safe_lib_eval_exec :: proc(pos: u32) -> bool {
	if !source_is_combined {
		return false
	}
	p := path_at(pos)
	if ld_in_lib(p) {
		return strings.has_suffix(p, "collections/__init__.py") ||
			strings.has_suffix(p, "collections\\__init__.py") ||
			strings.has_suffix(p, "dataclasses.py") ||
			strings.has_suffix(p, "hashlib.py") ||
			strings.has_suffix(p, "inspect.py") ||
			strings.has_suffix(p, "importlib/_bootstrap.py") ||
			strings.has_suffix(p, "importlib\\_bootstrap.py") ||
			strings.has_suffix(p, "importlib/_bootstrap_external.py") ||
			strings.has_suffix(p, "importlib\\_bootstrap_external.py")
	}
	if strings.contains(p, "site-packages") {
		return strings.has_suffix(p, "attr/_make.py") || strings.has_suffix(p, "attr\\_make.py")
	}
	return false
}

// True when `e` is `self.__class__.__mro__` or `cls.__mro__` for the current runtime class method.
pr_is_self_mro_expr :: proc(st: ^Prune_State, e: u32) -> bool {
	if st.cur_rt_cls < 0 || st.cur_self_name == 0 || e == 0 {
		return false
	}
	nd := nodes[e]
	if nd.kind != .Attribute || intern_get(nd.b) != "__mro__" {
		return false
	}
	base := nodes[nd.a]
	if base.kind == .Name && base.a == st.cur_self_name {
		return true
	}
	if base.kind == .Attribute && intern_get(base.b) == "__class__" &&
	   nodes[base.a].kind == .Name && nodes[base.a].a == st.cur_self_name {
		return true
	}
	return false
}

// Counts mentions of a Name node with interned name `target` inside expression/statement subtree `n`.
pr_count_name_expr :: proc(n: u32, target: u32) -> int {
	if n == 0 {
		return 0
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Name:
		return 1 if nd.a == target else 0
	case .Unary, .Attribute, .Starred:
		return pr_count_name_expr(nd.a, target)
	case .Binary, .Bool_Op, .Subscript, .Super, .Walrus:
		return pr_count_name_expr(nd.a, target) + pr_count_name_expr(nd.b, target)
	case .If_Exp, .Slice:
		return pr_count_name_expr(nd.a, target) + pr_count_name_expr(nd.b, target) + pr_count_name_expr(nd.c, target)
	case .Compare:
		total := pr_count_name_expr(nd.a, target)
		words := list_get(nd.b)
		for i := 1; i < len(words); i += 2 {
			total += pr_count_name_expr(words[i], target)
		}
		return total
	case .Call:
		total := pr_count_name_expr(nd.a, target)
		for arg in list_get(nd.b) {
			total += pr_count_name_expr(arg, target)
		}
		kws := list_get(nd.c)
		for i := 1; i < len(kws); i += 2 {
			total += pr_count_name_expr(kws[i], target)
		}
		return total
	case .List_Display, .Tuple_Display, .Set_Display, .Dict_Display:
		total := 0
		for item in list_get(nd.a) {
			total += pr_count_name_expr(item, target)
		}
		return total
	case .List_Comp, .Gen_Exp:
		total := pr_count_name_expr(nd.a, target)
		for cl in list_get(nd.b) {
			cf := nodes[cl]
			total += pr_count_name_expr(cf.a, target) + pr_count_name_expr(cf.b, target)
			for cond in list_get(cf.c) {
				total += pr_count_name_expr(cond, target)
			}
		}
		return total
	case .Lambda:
		total := pr_count_name_expr(nd.b, target)
		params := list_get(nd.a)
		for k := 0; k + 2 < len(params); k += 3 {
			_, dflt := param_split(params[k + 1])
			total += pr_count_name_expr(dflt, target)
		}
		return total
	}
	return 0
}

pr_count_name_stmts :: proc(stmts: []u32, target: u32, skip_idx: int) -> int {
	total := 0
	for s, idx in stmts {
		if idx == skip_idx {
			continue
		}
		total += pr_count_name_stmt(s, target)
	}
	return total
}

pr_count_name_stmt :: proc(s: u32, target: u32) -> int {
	if s == 0 {
		return 0
	}
	nd := nodes[s]
	#partial switch nd.kind {
	case .Expr_Stmt, .Return:
		return pr_count_name_expr(nd.a, target)
	case .Assign:
		total := pr_count_name_expr(nd.a, target) + pr_count_name_expr(nd.b, target)
		for t in list_get(nd.c) {
			total += pr_count_name_expr(t, target)
		}
		return total
	case .Ann_Assign:
		return pr_count_name_expr(nd.a, target) + pr_count_name_expr(nd.c, target)
	case .Aug_Assign, .Assert, .Raise:
		return pr_count_name_expr(nd.a, target) + pr_count_name_expr(nd.b, target)
	case .Del:
		total := 0
		for t in list_get(nd.a) {
			total += pr_count_name_expr(t, target)
		}
		return total
	case .If:
		return pr_count_name_expr(nd.a, target) + pr_count_name_stmts(list_get(nd.b), target, -1) + pr_count_name_stmts(list_get(nd.c), target, -1)
	case .While:
		return pr_count_name_expr(nd.a, target) + pr_count_name_stmts(list_get(nd.b), target, -1)
	case .For:
		return pr_count_name_expr(nd.a, target) + pr_count_name_expr(nd.b, target) + pr_count_name_stmts(list_get(nd.c), target, -1)
	case .Try:
		total := pr_count_name_stmts(list_get(nd.a), target, -1)
		total += pr_count_name_stmts(list_get(nd.c), target, -1)
		total += pr_count_name_stmts(list_get(nd.d), target, -1)
		for h in list_get(nd.b) {
			hn := nodes[h]
			total += pr_count_name_expr(hn.a, target) + pr_count_name_stmts(list_get(hn.c), target, -1)
		}
		return total
	}
	return 0
}

// Checks whether an expression calls abstractmethod(...) (possibly nested in other decorators).
pr_expr_is_abstractmethod :: proc(st: ^Prune_State, e: u32) -> bool {
	if e == 0 {
		return false
	}
	nd := nodes[e]
	if nd.kind != .Call {
		return false
	}
	callee := nodes[nd.a]
	if callee.kind == .Name && pr_display_text(callee.a) == "abstractmethod" {
		return true
	}
	if callee.kind == .Attribute && callee.b == st.abstractmethod_id {
		return true
	}
	for arg in list_get(nd.b) {
		if pr_expr_is_abstractmethod(st, arg) {
			return true
		}
	}
	return false
}

// Counts occurrences of `ns_param["key"]` inside expression/statement subtrees.
pr_count_ns_key_expr :: proc(n: u32, ns_param: u32, key: u32) -> int {
	if n == 0 {
		return 0
	}
	nd := nodes[n]
	#partial switch nd.kind {
	case .Subscript:
		hit := 1 if (nodes[nd.a].kind == .Name && nodes[nd.a].a == ns_param && nodes[nd.b].kind == .Str_Lit && nodes[nd.b].a == key) else 0
		return hit + pr_count_ns_key_expr(nd.a, ns_param, key) + pr_count_ns_key_expr(nd.b, ns_param, key)
	case .Unary, .Attribute, .Starred:
		return pr_count_ns_key_expr(nd.a, ns_param, key)
	case .Binary, .Bool_Op, .Super, .Walrus:
		return pr_count_ns_key_expr(nd.a, ns_param, key) + pr_count_ns_key_expr(nd.b, ns_param, key)
	case .If_Exp, .Slice:
		return pr_count_ns_key_expr(nd.a, ns_param, key) + pr_count_ns_key_expr(nd.b, ns_param, key) + pr_count_ns_key_expr(nd.c, ns_param, key)
	case .Compare:
		total := pr_count_ns_key_expr(nd.a, ns_param, key)
		words := list_get(nd.b)
		for i := 1; i < len(words); i += 2 {
			total += pr_count_ns_key_expr(words[i], ns_param, key)
		}
		return total
	case .Call:
		total := pr_count_ns_key_expr(nd.a, ns_param, key)
		for arg in list_get(nd.b) {
			total += pr_count_ns_key_expr(arg, ns_param, key)
		}
		kws := list_get(nd.c)
		for i := 1; i < len(kws); i += 2 {
			total += pr_count_ns_key_expr(kws[i], ns_param, key)
		}
		return total
	case .List_Display, .Tuple_Display, .Set_Display, .Dict_Display:
		total := 0
		for item in list_get(nd.a) {
			total += pr_count_ns_key_expr(item, ns_param, key)
		}
		return total
	case .List_Comp, .Gen_Exp:
		total := pr_count_ns_key_expr(nd.a, ns_param, key)
		for cl in list_get(nd.b) {
			cf := nodes[cl]
			total += pr_count_ns_key_expr(cf.a, ns_param, key) + pr_count_ns_key_expr(cf.b, ns_param, key)
			for cond in list_get(cf.c) {
				total += pr_count_ns_key_expr(cond, ns_param, key)
			}
		}
		return total
	case .Lambda:
		total := pr_count_ns_key_expr(nd.b, ns_param, key)
		params := list_get(nd.a)
		for k := 0; k + 2 < len(params); k += 3 {
			_, dflt := param_split(params[k + 1])
			total += pr_count_ns_key_expr(dflt, ns_param, key)
		}
		return total
	}
	return 0
}

pr_count_ns_key_stmts :: proc(stmts: []u32, ns_param: u32, key: u32) -> int {
	total := 0
	for s in stmts {
		total += pr_count_ns_key_stmt(s, ns_param, key)
	}
	return total
}

pr_count_ns_key_stmt :: proc(s: u32, ns_param: u32, key: u32) -> int {
	if s == 0 {
		return 0
	}
	nd := nodes[s]
	#partial switch nd.kind {
	case .Expr_Stmt, .Return:
		return pr_count_ns_key_expr(nd.a, ns_param, key)
	case .Assign:
		total := pr_count_ns_key_expr(nd.a, ns_param, key) + pr_count_ns_key_expr(nd.b, ns_param, key)
		for t in list_get(nd.c) {
			total += pr_count_ns_key_expr(t, ns_param, key)
		}
		return total
	case .Ann_Assign:
		return pr_count_ns_key_expr(nd.a, ns_param, key) + pr_count_ns_key_expr(nd.c, ns_param, key)
	case .Aug_Assign, .Assert, .Raise:
		return pr_count_ns_key_expr(nd.a, ns_param, key) + pr_count_ns_key_expr(nd.b, ns_param, key)
	case .Del:
		total := 0
		for t in list_get(nd.a) {
			total += pr_count_ns_key_expr(t, ns_param, key)
		}
		return total
	case .If:
		return pr_count_ns_key_expr(nd.a, ns_param, key) + pr_count_ns_key_stmts(list_get(nd.b), ns_param, key) + pr_count_ns_key_stmts(list_get(nd.c), ns_param, key)
	case .While:
		return pr_count_ns_key_expr(nd.a, ns_param, key) + pr_count_ns_key_stmts(list_get(nd.b), ns_param, key)
	case .For:
		return pr_count_ns_key_expr(nd.a, ns_param, key) + pr_count_ns_key_expr(nd.b, ns_param, key) + pr_count_ns_key_stmts(list_get(nd.c), ns_param, key)
	case .Try:
		total := pr_count_ns_key_stmts(list_get(nd.a), ns_param, key)
		total += pr_count_ns_key_stmts(list_get(nd.c), ns_param, key)
		total += pr_count_ns_key_stmts(list_get(nd.d), ns_param, key)
		for h in list_get(nd.b) {
			hn := nodes[h]
			total += pr_count_ns_key_expr(hn.a, ns_param, key) + pr_count_ns_key_stmts(list_get(hn.c), ns_param, key)
		}
		return total
	}
	return 0
}

pr_is_ns_store :: proc(s: u32, ns_param: u32) -> (key: u32, rhs: u32, ok: bool) {
	nd := nodes[s]
	if nd.kind != .Assign || nd.c != 0 || nodes[nd.a].kind != .Subscript {
		return 0, 0, false
	}
	sub := nodes[nd.a]
	if nodes[sub.a].kind == .Name && nodes[sub.a].a == ns_param && nodes[sub.b].kind == .Str_Lit {
		return nodes[sub.b].a, nd.b, true
	}
	return 0, 0, false
}

// Inspects a runtime class body function (`__canopy_cbodyN_K`) and collects its prunable plain methods
// and any @abstractmethod names.
pr_index_rt_class :: proc(st: ^Prune_State, inst_idx: int) {
	inst := ck_insts[inst_idx]
	fn := nodes[inst.node]
	if fn.kind != .Func_Def {
		return
	}
	fname := intern_get(fn.a)
	if !rtc_body_name(fn.a) && !strings.contains(fname, "__canopy_cdef") {
		return
	}
	stmts := list_get(fn.c)
	if len(stmts) == 0 {
		return
	}
	last := nodes[stmts[len(stmts) - 1]]
	if last.kind != .Return || last.a == 0 {
		return
	}

	// Current PEP 3115 `__prepare__` format: `def __canopy_cbodyN_K(__canopy_nsN): ...; return __canopy_nsN`
	params := list_get(fn.b)
	if len(params) >= 3 && strings.contains(intern_get(params[0]), "__canopy_ns") &&
	   nodes[last.a].kind == .Name && nodes[last.a].a == params[0] {
		ns_param := params[0]
		rc_idx := len(st.rt_classes)
		orig_def := ck_tmpls[inst.tmpl].node
		p := path_at(fn.pos)
		rc := Prune_Rt_Class {
			cbody_inst    = inst_idx,
			ns_param      = ns_param,
			in_lib_random = source_is_combined && ld_in_lib(p) && strings.has_suffix(p, "random.py"),
			opaque        = .Decorated in nodes[orig_def].flags,
			body_pure     = true,
			skip_stmts    = make(map[int]bool, 8, context.temp_allocator),
			skip_pairs    = make(map[int]bool, 8, context.temp_allocator),
		}
		rc.site_stmts.allocator = context.temp_allocator
		rc.base_syms.allocator = context.temp_allocator
		rc.base_rts.allocator = context.temp_allocator
		rc.sub_rts.allocator = context.temp_allocator
		rc.all_insts.allocator = context.temp_allocator
		rc.abstract_names.allocator = context.temp_allocator
		rc.methods.allocator = context.temp_allocator

		body_stmts := stmts[:len(stmts) - 1]
		defined_ns_keys := make(map[u32]bool, 32, context.temp_allocator)
		for si := 0; si < len(body_stmts); si += 1 {
			s := body_stmts[si]
			sn := nodes[s]
			// Record all lifted method instances created inside this cbody (for self/cls hierarchy tracking).
			if sn.kind == .Assign && sn.c == 0 && nodes[sn.b].kind == .Call && nodes[sn.b].builtin == .Closure {
				cargs := list_get(nodes[sn.b].b)
				if len(cargs) == 4 && nodes[cargs[0]].kind == .Name && nodes[cargs[0]].b != 0 && symbols[nodes[cargs[0]].b].kind == .Func {
					ti := emf_tmpl_of_sym(nodes[cargs[0]].b)
					if ti >= 0 && ck_tmpls[ti].dyn_inst >= 0 {
						di := ck_tmpls[ti].dyn_inst
						append(&rc.all_insts, di)
						st.rt_owner_of_inst[di] = rc_idx
					}
				}
			}
			// Track @abstractmethod bindings in `ns_param["k"] = abstractmethod(...)`
			if kname, rhs_n, ok := pr_is_ns_store(s, ns_param); ok {
				defined_ns_keys[kname] = true
				if pr_expr_is_abstractmethod(st, rhs_n) {
					append(&rc.abstract_names, kname)
				}
				if kname == st.init_subclass_id && !rc.in_lib_random {
					rc.defines_init_subclass = true
				}
			}
			// Identify prunable method binding pairs:
			//   si:   vname = __canopy_closure(lifted_fn, env, dflt, qual)
			//   si+1: ns_param["kname"] = vname | (classmethod|staticmethod|property)(vname)
			if si + 1 < len(body_stmts) && sn.kind == .Assign && sn.c == 0 && nodes[sn.a].kind == .Name &&
			   nodes[sn.b].kind == .Call && nodes[sn.b].builtin == .Closure && nodes[sn.b].c == 0 {
				vname := nodes[sn.a].a
				cargs := list_get(nodes[sn.b].b)
				if kname, rhs2, is_ns := pr_is_ns_store(body_stmts[si + 1], ns_param); is_ns && !pr_is_meta_key(kname) && len(cargs) == 4 {
					r2 := nodes[rhs2]
					matched := false
					is_prop := false
					if r2.kind == .Name && r2.a == vname {
						matched = true
					} else if r2.kind == .Call && r2.c == 0 &&
					          (r2.builtin == .Classmethod || r2.builtin == .Staticmethod || r2.builtin == .Property ||
					           (source_is_combined && ld_in_lib(p) && strings.has_suffix(p, "enum.py") &&
					            nodes[r2.a].kind == .Name && pr_display_text(nodes[r2.a].a) == "property")) {
						r2args := list_get(r2.b)
						if len(r2args) == 1 && nodes[r2args[0]].kind == .Name && nodes[r2args[0]].a == vname {
							matched = true
							is_prop = r2.builtin == .Property || (r2.builtin == .None && pr_display_text(nodes[r2.a].a) == "property")
						}
					}
					if matched && nodes[cargs[0]].kind == .Name && nodes[cargs[0]].b != 0 &&
					   symbols[nodes[cargs[0]].b].kind == .Func &&
					   pr_is_pure_cbody_expr(cargs[1], ns_param, defined_ns_keys) && pr_is_pure_cbody_expr(cargs[2], ns_param, defined_ns_keys) && pr_is_pure_cbody_expr(cargs[3], ns_param, defined_ns_keys) &&
					   pr_count_name_expr(sn.b, vname) == 0 &&
					   pr_count_name_stmts(body_stmts, vname, -1) == 2 &&
					   pr_count_ns_key_stmts(body_stmts, ns_param, kname) == 1 {
						ti := emf_tmpl_of_sym(nodes[cargs[0]].b)
						if ti >= 0 && ck_tmpls[ti].dyn_inst >= 0 {
							target_inst := ck_tmpls[ti].dyn_inst
							is_auto_doc_get := source_is_combined && ld_in_lib(p) && strings.has_suffix(p, "dataclasses.py") &&
							                   strings.contains(fname, "_AutoDocstring") && intern_get(kname) == "__get__"
							append(&rc.methods, Prune_Rt_Method {
								stmt_idx    = si,
								store_idx   = si + 1,
								dict_pair   = -1,
								key_name    = kname,
								target_inst = target_inst,
								is_dunder   = false if is_auto_doc_get else pr_is_implicit_dunder(kname),
								is_property = is_prop,
								doc_trigger = is_auto_doc_get,
							})
							defined_ns_keys[kname] = true
							rc.skip_stmts[si] = true
							rc.skip_stmts[si + 1] = true
							if kname == st.init_subclass_id && !rc.in_lib_random {
								rc.defines_init_subclass = true
							}
							si += 1
							continue
						}
					}
				}
			}
			// Check if non-skipped body statement is side-effect-free (pure ns store or pass).
			if rc.body_pure {
				if sn.kind == .Pass {
					// pure
				} else if _, rhs_p, ok_p := pr_is_ns_store(s, ns_param); ok_p && pr_is_pure_cbody_expr(rhs_p, ns_param, defined_ns_keys) {
					// pure
				} else if sn.kind == .Assign && sn.c == 0 && nodes[sn.a].kind == .Name &&
				          pr_is_pure_cbody_expr(sn.b, ns_param, defined_ns_keys) {
					// pure local temp / default-arg capture (e.g. `__canopy_d0 = _unspecified`)
				} else if sn.kind == .Assign && sn.c == 0 && nodes[sn.a].kind == .Name &&
				          nodes[sn.b].kind == .Call && nodes[sn.b].builtin == .Closure && nodes[sn.b].c == 0 {
					cargs := list_get(nodes[sn.b].b)
					if !(len(cargs) == 4 && pr_is_pure_cbody_expr(cargs[1], ns_param, defined_ns_keys) && pr_is_pure_cbody_expr(cargs[2], ns_param, defined_ns_keys) && pr_is_pure_cbody_expr(cargs[3], ns_param, defined_ns_keys)) {
						rc.body_pure = false
					}
				} else if _, rhs_d, ok_d := pr_is_ns_store(s, ns_param); ok_d && nodes[rhs_d].kind == .Call && nodes[rhs_d].c == 0 &&
				          (nodes[rhs_d].builtin == .Classmethod || nodes[rhs_d].builtin == .Staticmethod || nodes[rhs_d].builtin == .Property) {
					rargs := list_get(nodes[rhs_d].b)
					for ra in rargs {
						if !pr_is_pure_cbody_expr(ra, ns_param, defined_ns_keys) {
							rc.body_pure = false
							break
						}
					}
				} else {
					rc.body_pure = false
				}
			}
		}

		st.cbody_of_inst[inst_idx] = rc_idx
		append(&st.rt_classes, rc)
		return
	}

	// Legacy Dict_Display return format fallback:
	if last.kind != .Return || last.a == 0 || nodes[last.a].kind != .Dict_Display {
		return
	}
	items := list_get(nodes[last.a].a)
	if len(items) < 2 || nodes[items[0]].kind != .Str_Lit || intern_get(nodes[items[0]].a) != "__module__" {
		return
	}
	if !rtc_body_name(fn.a) {
		// Confirm a __canopy_cdef function is a p_rt_class body (contains __firstlineno__ at index 2).
		if len(items) < 4 || nodes[items[2]].kind != .Str_Lit || intern_get(nodes[items[2]].a) != "__firstlineno__" {
			return
		}
	}

	rc_idx := len(st.rt_classes)
	orig_def := ck_tmpls[inst.tmpl].node
	p := path_at(fn.pos)
	rc := Prune_Rt_Class {
		cbody_inst    = inst_idx,
		in_lib_random = source_is_combined && ld_in_lib(p) && strings.has_suffix(p, "random.py"),
		opaque        = .Decorated in nodes[orig_def].flags,
		skip_stmts    = make(map[int]bool, 8, context.temp_allocator),
		skip_pairs    = make(map[int]bool, 8, context.temp_allocator),
	}
	rc.site_stmts.allocator = context.temp_allocator
	rc.base_syms.allocator = context.temp_allocator
	rc.base_rts.allocator = context.temp_allocator
	rc.sub_rts.allocator = context.temp_allocator
	rc.all_insts.allocator = context.temp_allocator
	rc.abstract_names.allocator = context.temp_allocator
	rc.methods.allocator = context.temp_allocator

	body_stmts := stmts[:len(stmts) - 1]

	// Record any var bound to abstractmethod(...) in this body, and map local var -> key_name in return dict.
	var_to_key := make(map[u32]u32, 16, context.temp_allocator)
	for i := 0; i + 1 < len(items); i += 2 {
		if is_dict_unpack_key(items[i]) {
			continue
		}
		if nodes[items[i]].kind == .Str_Lit && nodes[items[i + 1]].kind == .Name {
			var_to_key[nodes[items[i + 1]].a] = nodes[items[i]].a
		}
	}
	for s in body_stmts {
		sn := nodes[s]
		if sn.kind == .Assign && nodes[sn.a].kind == .Name && pr_expr_is_abstractmethod(st, sn.b) {
			if kname, ok := var_to_key[nodes[sn.a].a]; ok {
				append(&rc.abstract_names, kname)
			}
		}
	}

	// Identify prunable plain undecorated method bindings:
	//   __canopy_cbN_m = __canopy_closure(lifted_fn, env_tuple, dflt_tuple, qual)
	//   return { ..., "m": __canopy_cbN_m, ... }
	for pair := 0; pair + 1 < len(items); pair += 2 {
		knode := items[pair]
		vnode := items[pair + 1]
		if is_dict_unpack_key(knode) || nodes[knode].kind != .Str_Lit || nodes[vnode].kind != .Name {
			continue
		}
		kname := nodes[knode].a
		if pr_is_meta_key(kname) {
			continue
		}
		vname := nodes[vnode].a
		if !strings.contains(intern_get(vname), "__canopy_cb") {
			continue
		}
		// Must appear only once in the return dict values.
		dict_hits := 0
		for j := 0; j + 1 < len(items); j += 2 {
			dict_hits += pr_count_name_expr(items[j + 1], vname)
		}
		if dict_hits != 1 {
			continue
		}
		// Find the unique top-level assignment `vname = __canopy_closure(fn, env, dflt, qual)`.
		assign_idx := -1
		target_inst := -1
		for s, si in body_stmts {
			sn := nodes[s]
			if sn.kind != .Assign || sn.c != 0 || nodes[sn.a].kind != .Name || nodes[sn.a].a != vname {
				continue
			}
			if assign_idx >= 0 {
				assign_idx = -2
				break
			}
			rhs := nodes[sn.b]
			if rhs.kind != .Call || rhs.builtin != .Closure || rhs.c != 0 {
				assign_idx = -2
				break
			}
			args := list_get(rhs.b)
			if len(args) != 4 || nodes[args[0]].kind != .Name || nodes[args[0]].b == 0 || symbols[nodes[args[0]].b].kind != .Func {
				assign_idx = -2
				break
			}
			if !pr_is_pure_expr(args[1]) || !pr_is_pure_expr(args[2]) || !pr_is_pure_expr(args[3]) {
				assign_idx = -2
				break
			}
			ti := emf_tmpl_of_sym(nodes[args[0]].b)
			if ti < 0 || ck_tmpls[ti].dyn_inst < 0 {
				assign_idx = -2
				break
			}
			assign_idx = si
			target_inst = ck_tmpls[ti].dyn_inst
		}
		if assign_idx < 0 || target_inst < 0 {
			continue
		}
		// Must not be referenced anywhere else in body_stmts (nor in RHS of its own assignment).
		if pr_count_name_expr(nodes[body_stmts[assign_idx]].b, vname) != 0 {
			continue
		}
		if pr_count_name_stmts(body_stmts, vname, assign_idx) != 0 {
			continue
		}

		append(&rc.methods, Prune_Rt_Method {
			stmt_idx    = assign_idx,
			store_idx   = -1,
			dict_pair   = pair,
			key_name    = kname,
			target_inst = target_inst,
			is_dunder   = pr_is_implicit_dunder(kname),
		})
		rc.skip_stmts[assign_idx] = true
		rc.skip_pairs[pair] = true
	}

	st.cbody_of_inst[inst_idx] = rc_idx
	append(&st.rt_classes, rc)
}

// Returns whether a decorator expression refers to `@dataclass` or `@rich.repr.auto`.
pr_deco_kind :: proc(e: u32, block: []u32) -> (is_dc: bool, is_rich_repr: bool) {
	if e == 0 {
		return false, false
	}
	nd := nodes[e]
	if nd.kind == .Name && strings.contains(intern_get(nd.a), "__canopy_dc") {
		for s in block {
			sn := nodes[s]
			if sn.kind == .Assign && sn.c == 0 && nodes[sn.a].kind == .Name && nodes[sn.a].a == nd.a {
				if nodes[sn.b].kind == .Call {
					return pr_deco_kind(nodes[sn.b].a, block)
				}
				return pr_deco_kind(sn.b, block)
			}
		}
		return false, false
	}
	if nd.kind == .Name {
		return pr_display_text(nd.a) == "dataclass", false
	}
	if nd.kind == .Attribute {
		bt := intern_get(nd.b)
		if bt == "dataclass" {
			return true, false
		}
		if bt == "auto" {
			if (nodes[nd.a].kind == .Attribute && intern_get(nodes[nd.a].b) == "repr") ||
			   (nodes[nd.a].kind == .Name && pr_display_text(nodes[nd.a].a) == "repr") {
				return false, true
			}
		}
	}
	return false, false
}

pr_is_known_safe_class_deco :: proc(e: u32, block: []u32) -> bool {
	if e == 0 {
		return false
	}
	nd := nodes[e]
	if nd.kind == .Name && strings.contains(intern_get(nd.a), "__canopy_dc") {
		for s in block {
			sn := nodes[s]
			if sn.kind == .Assign && sn.c == 0 && nodes[sn.a].kind == .Name && nodes[sn.a].a == nd.a {
				if nodes[sn.b].kind == .Call {
					return pr_is_known_safe_class_deco(nodes[sn.b].a, block)
				}
				return pr_is_known_safe_class_deco(sn.b, block)
			}
		}
		return false
	}
	if nd.kind == .Name {
		switch pr_display_text(nd.a) {
		case "total_ordering", "final", "runtime_checkable":
			return true
		}
		return false
	}
	if nd.kind == .Attribute {
		switch intern_get(nd.b) {
		case "total_ordering", "final", "runtime_checkable":
			return true
		case "auto":
			if nodes[nd.a].kind == .Attribute && intern_get(nodes[nd.a].b) == "repr" {
				return true
			}
			if nodes[nd.a].kind == .Name && pr_display_text(nodes[nd.a].a) == "repr" {
				return true
			}
		}
	}
	return false
}

pr_all_class_decos_safe :: proc(rhs: u32, block: []u32, prep_sym: u32, cls_sym: u32) -> bool {
	cur := rhs
	for cur != 0 {
		nd := nodes[cur]
		if cls_sym != 0 && nd.kind == .Name && nd.b == cls_sym {
			return true
		}
		if nd.kind == .Call && nodes[nd.a].kind == .Subscript &&
		   nodes[nodes[nd.a].a].kind == .Name && nodes[nodes[nd.a].a].b == prep_sym {
			return true
		}
		if nd.kind == .Call && nd.c == 0 {
			args := list_get(nd.b)
			if len(args) == 1 && pr_is_known_safe_class_deco(nd.a, block) {
				cur = args[0]
				continue
			}
		}
		return false
	}
	return false
}

pr_scan_class_deco_flags :: proc(rc: ^Prune_Rt_Class, rhs: u32, block: []u32, prep_sym: u32, cls_sym: u32) {
	cur := rhs
	for cur != 0 {
		nd := nodes[cur]
		if cls_sym != 0 && nd.kind == .Name && nd.b == cls_sym {
			return
		}
		if nd.kind == .Call && nodes[nd.a].kind == .Subscript &&
		   nodes[nodes[nd.a].a].kind == .Name && nodes[nodes[nd.a].a].b == prep_sym {
			return
		}
		if nd.kind == .Call && nd.c == 0 {
			args := list_get(nd.b)
			if len(args) == 1 {
				is_dc, is_rr := pr_deco_kind(nd.a, block)
				if is_dc {
					rc.has_dataclass_deco = true
				}
				if is_rr {
					rc.has_rich_repr_deco = true
				}
				cur = args[0]
				continue
			}
		}
		return
	}
}

pr_is_safe_builtin_base :: proc(bt: string) -> bool {
	if bt == "object" || ck_is_exc_name(bt) {
		return true
	}
	switch bt {
	case "dict", "list", "tuple", "str", "int", "float", "bool", "bytes", "bytearray",
	     "set", "frozenset", "complex", "memoryview", "slice", "range", "frozendict":
		return true
	}
	return false
}

// Returns the unconditional top-level statement slice of a dynamic module init function
// (`__canopy_init_mN`), unwrapping the synthetic `try: ... except BaseException: ...` rollback guard.
pr_init_body_stmts :: proc(fn_node: u32) -> []u32 {
	fstmts := list_get(nodes[fn_node].c)
	if len(fstmts) == 3 && nodes[fstmts[2]].kind == .Try {
		return list_get(nodes[fstmts[2]].a)
	}
	return fstmts
}

// Inspects module top-level statements to link each runtime class body function `cbody()`
// to its creation assignment `K = meta("K", (bases...), cbody())` (and optional `__canopy_clsN_K` cell).
pr_link_rt_class_sites :: proc(st: ^Prune_State, stmts: []u32) {
	// Index single-assigned module-level globals with exact module target (`mod_sym_to_mi`)
	// and native CFFI ext/lib/ffi objects (`native_opaque_syms`) first so metaclass and base-class
	// attribute expressions (e.g. `abc.ABCMeta`, `_abc.Loader`) resolve cleanly below.
	name_to_glob_sym := make(map[u32]u32, 256, context.temp_allocator)
	for sym, sid in symbols {
		if sym.kind == .Global {
			name_to_glob_sym[sym.name] = u32(sid)
		}
	}
	// Modules whose own body explicitly mutates their namespace via `globals()` or `setattr(self_mod, ...)`.
	mod_self_mutates := make(map[int]bool, 16, context.temp_allocator)
	for ni in 1 ..< len(nodes) {
		nd := nodes[ni]
		if nd.kind == .Call && (nd.builtin == .Globals || nd.builtin == .Setattr || nd.builtin == .Delattr) {
			if nd.pos != 0 {
				mod_self_mutates[pr_mod_of_pos(st, nd.pos)] = true
			}
		} else if nd.kind == .Subscript && nd.c == GLOBALS_ACCESS {
			if nd.pos != 0 {
				mod_self_mutates[pr_mod_of_pos(st, nd.pos)] = true
			}
		}
	}
	mod_only_cffi_dyn :: proc(mi: int, self_mut: map[int]bool) -> bool {
		if mi < 0 || mi >= len(ld_modules) {
			return false
		}
		rec := ld_modules[mi]
		if !rec.has_dyn_attrs {
			return true
		}
		if self_mut[mi] || rec.self_replaced || len(rec.dyn_star_from) == 0 {
			return false
		}
		for ds in rec.dyn_star_from {
			if ds < 0 || ds >= len(ld_modules) || !strings.has_suffix(ld_modules[ds].path, "#lib") {
				return false
			}
		}
		return true
	}
	assign_cnt_mod := make(map[u32]int, 128, context.temp_allocator)
	for ni in 1 ..< len(nodes) {
		nd := nodes[ni]
		if nd.kind == .Assign && nd.c == 0 && nd.a != 0 && nodes[nd.a].kind == .Name &&
		   nodes[nd.a].b != 0 && int(nodes[nd.a].b) < len(symbols) &&
		   symbols[nodes[nd.a].b].kind == .Global {
			// Ignore dynamic-init placeholder `g = None`.
			if nd.b != 0 && nodes[nd.b].kind == .None_Lit {
				continue
			}
			assign_cnt_mod[nodes[nd.a].b] += 1
		} else if nd.kind == .Aug_Assign && nd.a != 0 && nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 && int(nodes[nd.a].b) < len(symbols) {
			assign_cnt_mod[nodes[nd.a].b] += 2
		}
	}
	is_cffi_load_ext :: proc(rhs: u32) -> bool {
		if rhs == 0 {
			return false
		}
		rn := nodes[rhs]
		return rn.kind == .Call && nodes[rn.a].kind == .Attribute && intern_get(nodes[rn.a].b) == "_load_ext" &&
		       nodes[nodes[rn.a].a].kind == .Name && strings.contains(intern_get(nodes[nodes[rn.a].a].a), "_cffi_cb")
	}
	scan_scoped_sym_defs :: proc(st: ^Prune_State, acnt: map[u32]int, n2g: map[u32]u32, self_mut: map[int]bool, block: []u32) -> bool {
		changed := false
		for s in block {
			nd := nodes[s]
			if nd.kind == .If {
				if scan_scoped_sym_defs(st, acnt, n2g, self_mut, list_get(nd.b)) { changed = true }
				if scan_scoped_sym_defs(st, acnt, n2g, self_mut, list_get(nd.c)) { changed = true }
				continue
			}
			if nd.kind == .Try {
				if scan_scoped_sym_defs(st, acnt, n2g, self_mut, list_get(nd.a)) { changed = true }
				for h in list_get(nd.b) {
					if scan_scoped_sym_defs(st, acnt, n2g, self_mut, list_get(nodes[h].c)) { changed = true }
				}
				if scan_scoped_sym_defs(st, acnt, n2g, self_mut, list_get(nd.c)) { changed = true }
				if scan_scoped_sym_defs(st, acnt, n2g, self_mut, list_get(nd.d)) { changed = true }
				continue
			}
			if nd.kind != .Assign || nd.c != 0 || nodes[nd.a].kind != .Name || nodes[nd.a].b == 0 {
				continue
			}
			gsym := nodes[nd.a].b
			if symbols[gsym].kind != .Global || acnt[gsym] != 1 {
				continue
			}
			if !(gsym in st.mod_sym_to_mi) {
				if mi, kind := pr_resolve_mod_idx(st, nd.b, nd.pos); kind != .Unknown {
					st.mod_sym_to_mi[gsym] = mi
					changed = true
				}
			}
			if !st.native_opaque_syms[gsym] {
				rhs := nodes[nd.b]
				if is_cffi_load_ext(nd.b) {
					st.native_opaque_syms[gsym] = true
					changed = true
				} else if rhs.kind == .Attribute && nodes[rhs.a].kind == .Name && nodes[rhs.a].b != 0 &&
				          st.native_opaque_syms[nodes[rhs.a].b] &&
				          (intern_get(rhs.b) == "lib" || intern_get(rhs.b) == "ffi") {
					st.native_opaque_syms[gsym] = true
					changed = true
				} else if rhs.kind == .Name && rhs.b != 0 && st.native_opaque_syms[rhs.b] {
					st.native_opaque_syms[gsym] = true
					changed = true
				} else {
					// Re-export `from mod import rl` lowered to `sys.modules["mod"].rl` or `getattr(sys.modules["mod"], "rl")`
					// where `mod.rl` is a native CFFI object.
					recv_n: u32 = 0
					attr_id: u32 = 0
					if rhs.kind == .Attribute {
						recv_n = rhs.a
						attr_id = rhs.b
					} else if rhs.kind == .Call && rhs.builtin == .Getattr {
						gargs := list_get(rhs.b)
						if len(gargs) >= 2 && nodes[gargs[1]].kind == .Str_Lit {
							recv_n = gargs[0]
							attr_id = nodes[gargs[1]].a
						}
					}
					if recv_n != 0 && attr_id != 0 {
						if r_mi, r_kind := pr_resolve_mod_idx(st, recv_n, nd.pos); r_kind == .Py_Mod && mod_only_cffi_dyn(r_mi, self_mut) {
							if ren, has_ren := ld_modules[r_mi].rename[attr_id]; has_ren {
								if src_sym, has_s := n2g[ren]; has_s && st.native_opaque_syms[src_sym] {
									st.native_opaque_syms[gsym] = true
									changed = true
								}
							}
						}
					}
				}
			}
		}
		return changed
	}
	for _ in 0 ..< 6 {
		any_c := scan_scoped_sym_defs(st, assign_cnt_mod, name_to_glob_sym, mod_self_mutates, stmts)
		for ii in 0 ..< len(ck_insts) {
			if !st.inst_orig_used[ii] {
				continue
			}
			fn := nodes[ck_insts[ii].node]
			if fn.kind == .Func_Def && strings.has_prefix(intern_get(fn.a), "__canopy_init_m") {
				if scan_scoped_sym_defs(st, assign_cnt_mod, name_to_glob_sym, mod_self_mutates, pr_init_body_stmts(ck_insts[ii].node)) {
					any_c = true
				}
			}
		}
		if !any_c {
			break
		}
	}

	cbody_var_to_rc := make(map[u32]int, 16, context.temp_allocator)

	cbody_call_idx :: proc(st: ^Prune_State, cbody_var_to_rc: map[u32]int, e: u32) -> int {
		if e == 0 || nodes[e].kind != .Call {
			return -1
		}
		cn := nodes[e]
		if nodes[cn.a].kind != .Name || nodes[cn.a].b == 0 {
			return -1
		}
		if cn.builtin == .None && cn.d == 0 {
			ii := emf_inst_index(nodes[cn.a].b)
			if ii >= 0 {
				if idx, ok := st.cbody_of_inst[ii]; ok {
					return idx
				}
			}
		}
		if cn.builtin == .None && Method(cn.d) == .Call_Value {
			if idx, ok := cbody_var_to_rc[nodes[cn.a].b]; ok {
				return idx
			}
		}
		return -1
	}

	linked := make([]bool, len(st.rt_classes), context.temp_allocator)
	in_cond_linked := make([]bool, len(st.rt_classes), context.temp_allocator)

	scan_block :: proc(st: ^Prune_State, cbody_var_to_rc: ^map[u32]int, linked: []bool, in_cond_linked: []bool, n2g: map[u32]u32, block: []u32, in_cond: bool) {
		for i := 0; i < len(block); i += 1 {
			s := block[i]
			nd := nodes[s]
			if nd.kind == .If {
				scan_block(st, cbody_var_to_rc, linked, in_cond_linked, n2g, list_get(nd.b), true)
				scan_block(st, cbody_var_to_rc, linked, in_cond_linked, n2g, list_get(nd.c), true)
				continue
			}
			if nd.kind == .Try {
				scan_block(st, cbody_var_to_rc, linked, in_cond_linked, n2g, list_get(nd.a), true)
				for h in list_get(nd.b) {
					scan_block(st, cbody_var_to_rc, linked, in_cond_linked, n2g, list_get(nodes[h].c), true)
				}
				scan_block(st, cbody_var_to_rc, linked, in_cond_linked, n2g, list_get(nd.c), true)
				scan_block(st, cbody_var_to_rc, linked, in_cond_linked, n2g, list_get(nd.d), true)
				continue
			}
			// New PEP 3115 `__prepare__` pattern:
			//   [i-2] __canopy_basesN = (B1, B2, ...)
			//   [i-1] __canopy_prepN = __canopy_prepare(meta, "K", __canopy_basesN, **kws)
			//   [i  ] __canopy_cbodyN_K(__canopy_prepN[1])
			//   [i+1] [__canopy_clsN_K = __canopy_prepN[0](...)]
			//   [i+1 or i+2] K = [decos...](...)
			// Note: circular-import modules may insert `__canopy_b_* = True` flag assignments between steps.
			is_flag_assign :: proc(sn_id: u32) -> bool {
				sn := nodes[sn_id]
				return sn.kind == .Assign && sn.c == 0 && nodes[sn.a].kind == .Name &&
				       nodes[sn.b].kind == .Bool_Lit && strings.contains(intern_get(nodes[sn.a].a), "__canopy_bound_")
			}
			if nd.kind == .Expr_Stmt {
				rc_idx := cbody_call_idx(st, cbody_var_to_rc^, nd.a)
				if rc_idx >= 0 && i > 0 {
					prep_idx := i - 1
					for prep_idx > 0 && is_flag_assign(block[prep_idx]) {
						prep_idx -= 1
					}
					prev := nodes[block[prep_idx]]
					if prev.kind == .Assign && prev.c == 0 && nodes[prev.a].kind == .Name && nodes[prev.a].b != 0 &&
					   nodes[prev.b].kind == .Call && nodes[prev.b].builtin == .Cls_Prepare {
						prep_sym := nodes[prev.a].b
						st.rt_by_prep_sym[prep_sym] = rc_idx
						pargs := list_get(nodes[prev.b].b)
						if linked[rc_idx] {
							st.rt_classes[rc_idx].used = true
							continue
						}
						linked[rc_idx] = true
						in_cond_linked[rc_idx] = in_cond
						rc := &st.rt_classes[rc_idx]
						// Inspect metaclass argument `pargs[0]`.
						if len(pargs) >= 1 {
							mn := nodes[pargs[0]]
							meta_ok := false
							if mn.kind == .Name && mn.b != 0 && symbols[mn.b].kind == .Builtin && symbols[mn.b].builtin == .Type {
								meta_ok = true
							} else if mn.kind == .Name && pr_is_lib_known_meta_name(nd.pos, mn.a) {
								meta_ok = true
							} else if mn.kind == .Name && mn.b != 0 && source_is_combined && pr_display_text(mn.a) == "ABCMeta" &&
							          (ld_in_lib(path_at(nd.pos)) || strings.contains(path_at(nd.pos), "site-packages")) {
								meta_ok = true
							} else if mn.kind == .Attribute && intern_get(mn.b) == "ABCMeta" && source_is_combined &&
							          (ld_in_lib(path_at(nd.pos)) || strings.contains(path_at(nd.pos), "site-packages")) {
								if r_mi, r_k := pr_resolve_mod_idx(st, mn.a, nd.pos); r_k == .Py_Mod &&
								   ld_modules[r_mi].name_text == "abc" && ld_in_lib(ld_modules[r_mi].path) {
									meta_ok = true
								}
							}
							if !meta_ok {
								rc.is_custom_meta = true
								rc.opaque = true
							}
						}
						// Inspect bases tuple from `__canopy_basesN = (...)` (searching backwards for `pargs[2]`).
						bases_stmt_idx := -1
						if len(pargs) >= 3 && nodes[pargs[2]].kind == .Name && nodes[pargs[2]].b != 0 {
							bsym_var := nodes[pargs[2]].b
							for bi := prep_idx - 1; bi >= 0 && bi >= prep_idx - 16; bi -= 1 {
								bs := nodes[block[bi]]
								if bs.kind == .Assign && bs.c == 0 && nodes[bs.a].kind == .Name && nodes[bs.a].b == bsym_var {
									bases_stmt_idx = bi
									break
								}
							}
						}
						if bases_stmt_idx >= 0 {
							b_stmt := nodes[block[bases_stmt_idx]]
							if b_stmt.kind == .Assign && b_stmt.c == 0 && nodes[b_stmt.b].kind == .Tuple_Display {
								bitems := list_get(nodes[b_stmt.b].a)
								rc.has_bases = len(bitems) > 0
								for b in bitems {
									bn := nodes[b]
									if bn.kind == .Name && bn.b != 0 {
										bsym := symbols[bn.b]
										if bsym.kind == .Builtin && bsym.builtin == .Type {
											// Metaclass definition `class MyMeta(type):`: MyMeta itself uses `type`
											// as its metaclass; classes using `metaclass=MyMeta` get `is_custom_meta`/`opaque`.
										} else if bsym.kind == .Global {
											append(&rc.base_syms, bn.b)
										} else if bsym.kind == .Class {
											// Static class base: never custom meta
										} else if bsym.kind == .Builtin {
											bt := pr_display_text(bn.a)
											if !pr_is_safe_builtin_base(bt) {
												rc.has_unknown_base = true
											}
										} else {
											rc.has_unknown_base = true
										}
									} else if bn.kind == .Subscript && nodes[bn.a].kind == .Name &&
									          (pr_display_text(nodes[bn.a].a) == "Generic" || pr_display_text(nodes[bn.a].a) == "Protocol") {
										// `Generic[T]` / `Protocol[T]`: typing base, no custom metaclass
									} else if bn.kind == .Name && bn.b == 0 && bn.d == ATTR_NATIVE &&
									          intern_get(bn.a) == "ModuleType" && (intern_get(bn.c) == "types" || intern_get(bn.c) == "_types") {
										// Built-in `types.ModuleType`: standard `type` metaclass, no `__init_subclass__`.
									} else if bn.kind == .Attribute && intern_get(bn.b) == "ModuleType" &&
									          nodes[bn.a].kind == .Name && pr_display_text(nodes[bn.a].a) == "types" && ld_in_lib(path_at(nd.pos)) {
										// Built-in `types.ModuleType` base in stdlib.
									} else if bn.kind == .Attribute {
										if r_mi, r_k := pr_resolve_mod_idx(st, bn.a, nd.pos); r_k == .Py_Mod && !ld_modules[r_mi].self_replaced {
											if ld_modules[r_mi].name_text == "types" && intern_get(bn.b) == "ModuleType" && ld_in_lib(ld_modules[r_mi].path) {
												// Built-in `types.ModuleType` base.
											} else if ren, has_ren := ld_modules[r_mi].rename[bn.b]; has_ren {
												if bsym, has_s := n2g[ren]; has_s {
													append(&rc.base_syms, bsym)
												} else {
													rc.has_unknown_base = true
												}
											} else {
												rc.has_unknown_base = true
											}
										} else {
											rc.has_unknown_base = true
										}
									} else {
										rc.has_unknown_base = true
									}
								}
							} else {
								rc.has_bases = true
								rc.has_unknown_base = true
							}
						} else {
							rc.has_bases = true
							rc.has_unknown_base = true
						}
						// Link class binding statement(s) after `cbody(prep[1])`.
						if bases_stmt_idx >= 0 {
							append(&rc.site_stmts, block[bases_stmt_idx])
							if bases_stmt_idx + 1 < prep_idx && is_flag_assign(block[bases_stmt_idx + 1]) {
								append(&rc.site_stmts, block[bases_stmt_idx + 1])
							}
						}
						append(&rc.site_stmts, block[prep_idx])
						for fi := prep_idx + 1; fi < i; fi += 1 {
							append(&rc.site_stmts, block[fi])
						}
						append(&rc.site_stmts, s)
						has_prep_kws := nodes[prev.b].c != 0
						if has_prep_kws {
							rc.has_unknown_base = true
						}
						n1_idx := i + 1
						for n1_idx < len(block) && is_flag_assign(block[n1_idx]) {
							append(&rc.site_stmts, block[n1_idx])
							n1_idx += 1
						}
						if n1_idx < len(block) {
							next1 := nodes[block[n1_idx]]
							if next1.kind == .Assign && next1.c == 0 && nodes[next1.a].kind == .Name && nodes[next1.a].b != 0 &&
							   symbols[nodes[next1.a].b].kind == .Global {
								lhs1 := nodes[next1.a].b
								lhs1_name := intern_get(symbols[lhs1].name)
								n2_idx := n1_idx + 1
								for n2_idx < len(block) && is_flag_assign(block[n2_idx]) {
									append(&rc.site_stmts, block[n2_idx])
									n2_idx += 1
								}
								if strings.contains(lhs1_name, "__canopy_cls") && n2_idx < len(block) {
									next2 := nodes[block[n2_idx]]
									if next2.kind == .Assign && next2.c == 0 && nodes[next2.a].kind == .Name && nodes[next2.a].b != 0 &&
									   symbols[nodes[next2.a].b].kind == .Global {
										rc.hidden_cls_sym = lhs1
										rc.cls_sym = nodes[next2.a].b
										append(&rc.site_stmts, block[n1_idx], block[n2_idx])
										if n2_idx + 1 < len(block) && is_flag_assign(block[n2_idx + 1]) {
											append(&rc.site_stmts, block[n2_idx + 1])
										}
										pr_scan_class_deco_flags(rc, next2.b, block, prep_sym, lhs1)
										if nodes[next2.b].kind == .Name && nodes[next2.b].b == lhs1 {
											st.rt_alias_stmt[block[n2_idx]] = rc_idx
										} else if rc.opaque && !rc.is_custom_meta && pr_all_class_decos_safe(next2.b, block, prep_sym, lhs1) {
											rc.opaque = false
										}
										if rc.has_dataclass_deco {
											rc.opaque = true
										}
									}
								} else {
									rc.cls_sym = lhs1
									append(&rc.site_stmts, block[n1_idx])
									if n1_idx + 1 < len(block) && is_flag_assign(block[n1_idx + 1]) {
										append(&rc.site_stmts, block[n1_idx + 1])
									}
									pr_scan_class_deco_flags(rc, next1.b, block, prep_sym, 0)
									if rc.opaque && !rc.is_custom_meta && pr_all_class_decos_safe(next1.b, block, prep_sym, 0) {
										rc.opaque = false
									}
									if rc.has_dataclass_deco {
										rc.opaque = true
									}
								}
							}
						}
						if rc.cls_sym != 0 {
							if prev_rc, dup := st.rt_by_sym[rc.cls_sym]; dup {
								st.rt_classes[prev_rc].used = true
								rc.used = true
							} else {
								st.rt_by_sym[rc.cls_sym] = rc_idx
							}
						}
						if rc.hidden_cls_sym != 0 {
							st.rt_by_hidden[rc.hidden_cls_sym] = rc_idx
						}
						continue
					}
				}
				continue
			}
			if nd.kind != .Assign || nd.c != 0 || nodes[nd.a].kind != .Name || nodes[nd.a].b == 0 {
				continue
			}
			if symbols[nodes[nd.a].b].kind != .Global {
				continue
			}
			rhs := nodes[nd.b]
			if rhs.kind != .Call {
				continue
			}
			// Record hoisted conditional cbody closure: __canopy_cbodyN_K = __canopy_closure(__canopy_cdefM_K, ...)
			if rhs.builtin == .Closure {
				cargs := list_get(rhs.b)
				if len(cargs) >= 1 && nodes[cargs[0]].kind == .Name && nodes[cargs[0]].b != 0 && symbols[nodes[cargs[0]].b].kind == .Func {
					ti := emf_tmpl_of_sym(nodes[cargs[0]].b)
					if ti >= 0 && ck_tmpls[ti].dyn_inst >= 0 {
						if rc_idx, ok := st.cbody_of_inst[ck_tmpls[ti].dyn_inst]; ok {
							cbody_var_to_rc^[nodes[nd.a].b] = rc_idx
						}
					}
				}
				continue
			}
			args := list_get(rhs.b)
			if len(args) != 3 {
				continue
			}
			rc_idx := cbody_call_idx(st, cbody_var_to_rc^, args[2])
			if rc_idx < 0 {
				continue
			}
			if linked[rc_idx] {
				st.rt_classes[rc_idx].used = true
				continue
			}
			linked[rc_idx] = true
			rc := &st.rt_classes[rc_idx]
			if nodes[args[1]].kind == .Tuple_Display {
				rc.has_bases = len(list_get(nodes[args[1]].a)) > 0
			} else {
				rc.has_bases = true
			}

			lhs_sym := nodes[nd.a].b
			lhs_name := intern_get(symbols[lhs_sym].name)
			// Check for the two-statement super() pattern:
			//   __canopy_clsN_K = meta(...)
			//   K = __canopy_clsN_K
			if strings.contains(lhs_name, "__canopy_cls") && i + 1 < len(block) {
				next_s := block[i + 1]
				nn := nodes[next_s]
				if nn.kind == .Assign && nn.c == 0 && nodes[nn.a].kind == .Name && nodes[nn.a].b != 0 &&
				   symbols[nodes[nn.a].b].kind == .Global && nodes[nn.b].kind == .Name && nodes[nn.b].b == lhs_sym {
					rc.hidden_cls_sym = lhs_sym
					rc.cls_sym = nodes[nn.a].b
					st.rt_alias_stmt[next_s] = rc_idx
				}
			}
			if rc.cls_sym == 0 {
				rc.cls_sym = lhs_sym
			}
			if prev, dup := st.rt_by_sym[rc.cls_sym]; dup {
				st.rt_classes[prev].used = true
				rc.used = true
			} else {
				st.rt_by_sym[rc.cls_sym] = rc_idx
			}
			if rc.hidden_cls_sym != 0 {
				st.rt_by_hidden[rc.hidden_cls_sym] = rc_idx
			}
		}
	}

	scan_block(st, &cbody_var_to_rc, linked, in_cond_linked, name_to_glob_sym, stmts, false)
	// Also link runtime classes defined inside dynamic module init functions (`__canopy_init_m*`).
	for ii in 0 ..< len(ck_insts) {
		if !st.inst_orig_used[ii] {
			continue
		}
		fn := nodes[ck_insts[ii].node]
		if fn.kind == .Func_Def && strings.has_prefix(intern_get(fn.a), "__canopy_init_m") {
			scan_block(st, &cbody_var_to_rc, linked, in_cond_linked, name_to_glob_sym, pr_init_body_stmts(ck_insts[ii].node), false)
		}
	}
	// Any cbody not linked to a plain module-level assignment (e.g. local class in a function, decorated class)
	// is conservatively marked used so its dunders stay reachable once its cbody runs.
	for i in 0 ..< len(st.rt_classes) {
		if !linked[i] || st.rt_classes[i].opaque {
			st.rt_classes[i].used = true
		}
	}

	// Collect single-assigned global alias bindings `g = src_sym` (e.g. `from mod import Base`)
	// so subclass base symbols resolve through re-export aliases instead of setting `has_unknown_base`.
	sym_alias := make(map[u32]u32, 64, context.temp_allocator)
	sym_alias_bad := make(map[u32]bool, 32, context.temp_allocator)
	collect_sym_aliases :: proc(st: ^Prune_State, amap: ^map[u32]u32, bad: ^map[u32]bool, block: []u32, is_top_layer: bool) {
		for s in block {
			nd := nodes[s]
			if nd.kind == .Assign && nd.c == 0 && nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 &&
			   symbols[nodes[nd.a].b].kind == .Global {
				lhs := nodes[nd.a].b
				if is_top_layer && nd.b != 0 && nodes[nd.b].kind == .None_Lit {
					mi := pr_mod_of_pos(st, nd.pos)
					if mi > 0 && mi < len(ld_modules) && ld_modules[mi].dyn {
						continue
					}
				}
				if nodes[nd.b].kind == .Name && nodes[nd.b].b != 0 && nodes[nd.b].b != lhs && !bad^[lhs] {
					if _, dup := amap^[lhs]; dup {
						bad^[lhs] = true
						delete_key(amap, lhs)
					} else {
						amap^[lhs] = nodes[nd.b].b
					}
				} else {
					bad^[lhs] = true
					delete_key(amap, lhs)
				}
			}
		}
	}
	collect_sym_aliases(st, &sym_alias, &sym_alias_bad, stmts, true)
	for ii in 0 ..< len(ck_insts) {
		if !st.inst_orig_used[ii] {
			continue
		}
		fn := nodes[ck_insts[ii].node]
		if fn.kind == .Func_Def && strings.has_prefix(intern_get(fn.a), "__canopy_init_m") {
			collect_sym_aliases(st, &sym_alias, &sym_alias_bad, pr_init_body_stmts(ck_insts[ii].node), false)
		}
	}

	types_mod_type_name: u32 = 0
	if source_is_combined {
		if tmi, has_t := st.mod_name_to_mi["types"]; has_t && tmi > 0 && tmi < len(ld_modules) && ld_in_lib(ld_modules[tmi].path) {
			if ren, has_r := ld_modules[tmi].rename[intern("ModuleType")]; has_r {
				types_mod_type_name = ren
			}
		}
	}
	// Build runtime-class inheritance edges (`base_rts` / `sub_rts`) and propagate
	// `is_custom_meta` / `opaque` down to subclasses.
	for i in 0 ..< len(st.rt_classes) {
		for bsym in st.rt_classes[i].base_syms {
			cur_b := bsym
			for _ in 0 ..< 4 {
				if next_b, has_a := sym_alias[cur_b]; has_a {
					cur_b = next_b
				} else {
					break
				}
			}
			if base_rc, ok := st.rt_by_sym[cur_b]; ok && base_rc != i {
				append(&st.rt_classes[i].base_rts, base_rc)
				append(&st.rt_classes[base_rc].sub_rts, i)
			} else if symbols[cur_b].kind == .Class {
				// Static class base reached via alias: never custom meta
			} else if symbols[cur_b].kind == .Builtin && pr_is_safe_builtin_base(pr_display_text(symbols[cur_b].name)) {
				// Builtin non-metaclass base reached via alias
			} else if types_mod_type_name != 0 && symbols[cur_b].name == types_mod_type_name {
				// Built-in `types.ModuleType`: standard `type` metaclass, no `__init_subclass__`.
			} else {
				// Base is a non-runtime-class global (e.g. dynamic alias or external base)
				st.rt_classes[i].has_unknown_base = true
			}
		}
	}
	// Propagate `is_custom_meta` down inheritance chains (a subclass inherits its base's metaclass).
	for {
		prop := false
		for i in 0 ..< len(st.rt_classes) {
			if !st.rt_classes[i].is_custom_meta {
				continue
			}
			for sub in st.rt_classes[i].sub_rts {
				if !st.rt_classes[sub].is_custom_meta {
					st.rt_classes[sub].is_custom_meta = true
					st.rt_classes[sub].opaque = true
					st.rt_classes[sub].used = true
					prop = true
				}
			}
		}
		if !prop {
			break
		}
	}
	// For `@rich.repr.auto` classes, `auto_rich_repr` inspects `getattr(self, param.name)` for
	// each parameter of `__init__`; mark those parameter names in `global_dyn_attrs` (or mark
	// the class opaque if `__init__` is inherited).
	for i in 0 ..< len(st.rt_classes) {
		if !st.rt_classes[i].has_rich_repr_deco {
			continue
		}
		found_init := false
		for m in st.rt_classes[i].methods {
			if m.key_name == st.init_id && m.target_inst >= 0 && m.target_inst < len(ck_insts) {
				found_init = true
				fn := nodes[ck_insts[m.target_inst].node]
				params := list_get(fn.b)
				first_non_env := true
				for k := 0; k + 2 < len(params); k += 3 {
					pn := intern_get(params[k])
					if strings.has_prefix(pn, "__canopy_env") {
						continue
					}
					if first_non_env {
						first_non_env = false
						continue
					}
					pr_mark_global_attr(st, params[k])
				}
				break
			}
		}
		if !found_init {
			st.rt_classes[i].opaque = true
		}
	}
	// Propagate `opaque` down inheritance chains (e.g. subclasses of `@dataclass` or custom-decorated classes).
	for {
		prop := false
		for i in 0 ..< len(st.rt_classes) {
			if !st.rt_classes[i].opaque {
				continue
			}
			for sub in st.rt_classes[i].sub_rts {
				if !st.rt_classes[sub].opaque {
					st.rt_classes[sub].opaque = true
					prop = true
				}
			}
		}
		if !prop {
			break
		}
	}

	// Identify side-effect-free runtime classes whose entire creation can be deferred and omitted if `!rc.used`.
	has_init_sub_base := make([]bool, len(st.rt_classes), context.temp_allocator)
	for i in 0 ..< len(st.rt_classes) {
		if st.rt_classes[i].defines_init_subclass {
			has_init_sub_base[i] = true
		}
	}
	for {
		prop := false
		for i in 0 ..< len(st.rt_classes) {
			if !has_init_sub_base[i] {
				continue
			}
			for sub in st.rt_classes[i].sub_rts {
				if !has_init_sub_base[sub] {
					has_init_sub_base[sub] = true
					prop = true
				}
			}
		}
		if !prop {
			break
		}
	}
	for i in 0 ..< len(st.rt_classes) {
		rc := &st.rt_classes[i]
		orig_def := ck_tmpls[ck_insts[rc.cbody_inst].tmpl].node
		if linked[i] && !in_cond_linked[i] && !rc.used && rc.ns_param != 0 && rc.body_pure &&
		   !rc.opaque && !rc.is_custom_meta && !rc.has_unknown_base &&
		   !(.Decorated in nodes[orig_def].flags) && len(rc.site_stmts) >= 3 && rc.cls_sym != 0 {
			base_has_hook := false
			for b in rc.base_rts {
				if has_init_sub_base[b] {
					base_has_hook = true
					break
				}
			}
			if !base_has_hook {
				rc.pure_prunable = true
				for ss in rc.site_stmts {
					st.rt_deferred_stmt[ss] = i
				}
			}
		}
	}

	// Record enclosing init instance for deferred runtime class statements.
	tag_rt_enclosing :: proc(st: ^Prune_State, block: []u32, enc_init: int) {
		for s in block {
			if _, is_rt := st.rt_deferred_stmt[s]; is_rt {
				st.stmt_enclosing_init[s] = enc_init
			}
			nd := nodes[s]
			if nd.kind == .If {
				tag_rt_enclosing(st, list_get(nd.b), enc_init)
				tag_rt_enclosing(st, list_get(nd.c), enc_init)
			} else if nd.kind == .Try {
				tag_rt_enclosing(st, list_get(nd.a), enc_init)
				for h in list_get(nd.b) {
					tag_rt_enclosing(st, list_get(nodes[h].c), enc_init)
				}
				tag_rt_enclosing(st, list_get(nd.c), enc_init)
				tag_rt_enclosing(st, list_get(nd.d), enc_init)
			}
		}
	}
	tag_rt_enclosing(st, stmts, -1)
	for ii in 0 ..< len(ck_insts) {
		if !st.inst_orig_used[ii] {
			continue
		}
		fn := nodes[ck_insts[ii].node]
		if fn.kind == .Func_Def && strings.has_prefix(intern_get(fn.a), "__canopy_init_m") {
			tag_rt_enclosing(st, list_get(fn.c), ii)
		}
	}

	// Helpers for statement-level pure-init classification.
	pr_is_prim_no_dunder :: proc(e: u32) -> bool {
		if e == 0 {
			return false
		}
		nd := nodes[e]
		#partial switch nd.kind {
		case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit:
			return true
		}
		t := nd.type
		if t == TY_INVALID {
			return false
		}
		#partial switch types[t].kind {
		case .Int, .Float, .Bool, .Str, .None, .Tuple, .List, .Dict:
			return true
		}
		return false
	}

	pr_is_numeric_no_dunder :: proc(e: u32) -> bool {
		if e == 0 {
			return false
		}
		nd := nodes[e]
		if nd.kind == .Int_Lit || nd.kind == .Float_Lit || nd.kind == .Bool_Lit {
			return true
		}
		t := nd.type
		if t == TY_INVALID {
			return false
		}
		k := types[t].kind
		return k == .Int || k == .Float || k == .Bool
	}

	pr_is_int_no_dunder :: proc(e: u32) -> bool {
		if e == 0 {
			return false
		}
		nd := nodes[e]
		if nd.kind == .Int_Lit || nd.kind == .Bool_Lit {
			return true
		}
		t := nd.type
		return t != TY_INVALID && (types[t].kind == .Int || types[t].kind == .Bool)
	}

	pr_is_hashable_pure :: proc(st: ^Prune_State, e: u32, enc_mi: int) -> bool {
		if e == 0 {
			return false
		}
		nd := nodes[e]
		#partial switch nd.kind {
		case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit:
			return true
		case .Name:
			if .Maybe_Unbound in nd.flags || nd.b == 0 {
				return false
			}
			sk := symbols[nd.b].kind
			if sk == .Func || sk == .Class || sk == .Builtin {
				return true
			}
			if sk == .Global {
				t := nd.type
				if t != TY_INVALID {
					tk := types[t].kind
					if tk == .Int || tk == .Float || tk == .Bool || tk == .Str || tk == .None {
						return true
					}
				}
			}
			return false
		case .Tuple_Display:
			for it in list_get(nd.a) {
				if nodes[it].kind == .Starred || !pr_is_hashable_pure(st, it, enc_mi) {
					return false
				}
			}
			return true
		case .Unary:
			return (nd.op == .Neg || nd.op == .Pos || nd.op == .Invert) && pr_is_numeric_no_dunder(nd.a) && pr_is_hashable_pure(st, nd.a, enc_mi)
		}
		return false
	}

	pr_call_lib_fn_info :: proc(st: ^Prune_State, cn: Node) -> (path: string, name: string, ok: bool) {
		ti := -1
		if cn.builtin == .None && cn.d == 0 && !(.Bad_Arity in cn.flags) && nodes[cn.a].kind == .Name && nodes[cn.a].b != 0 {
			ii := emf_inst_index(nodes[cn.a].b)
			if ii >= 0 {
				ti = ck_insts[ii].tmpl
			}
		} else if cn.builtin == .None && Method(cn.d) == .Call_Value && nodes[cn.a].kind == .Name && nodes[cn.a].b != 0 {
			if tis, is_slot := st.slot_tmpls_of_sym[nodes[cn.a].b]; is_slot && len(tis) == 1 {
				ti = tis[0]
			}
		}
		if ti < 0 || ti >= len(ck_tmpls) {
			return "", "", false
		}
		di := ck_tmpls[ti].dyn_inst
		if di < 0 || di >= len(ck_insts) {
			return "", "", false
		}
		p := path_at(nodes[ck_insts[di].node].pos)
		if !source_is_combined || !ld_in_lib(p) {
			return "", "", false
		}
		return p, pr_display_text(nodes[ck_tmpls[ti].node].a), true
	}

	pr_is_pure_top_expr :: proc(st: ^Prune_State, e: u32, enc_mi: int, is_nt: ^bool) -> bool {
		if e == 0 {
			return true
		}
		nd := nodes[e]
		#partial switch nd.kind {
		case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit:
			return true
		case .Name:
			if nd.b == 0 {
				return false
			}
			sk := symbols[nd.b].kind
			if !(.Maybe_Unbound in nd.flags) {
				return sk == .Func || sk == .Class || sk == .Builtin || sk == .Global
			}
			// Inside cyclic dynamic init functions (where `unbound_opt` conservatively keeps
			// `.Maybe_Unbound`), a `from non_cyclic_mod import X` read of an unconditionally
			// defined symbol in a non-cyclic module cannot raise NameError once its init runs.
			if sk == .Global && source_is_combined && enc_mi > 0 && ld_in_cycle(enc_mi) {
				sym_node := symbols[nd.b].node
				if sym_node != 0 && int(sym_node) < len(nodes) {
					src_mi := pr_mod_of_pos(st, nodes[sym_node].pos)
					if src_mi > 0 && src_mi != enc_mi && !ld_in_cycle(src_mi) && !ld_modules[src_mi].has_dyn_attrs {
						if orig, has_orig := ld_display_names[symbols[nd.b].name]; has_orig && ld_modules[src_mi].uncond_defs[orig] {
							return true
						}
					}
				}
			}
			if sk == .Func || sk == .Class || sk == .Builtin {
				return true
			}
			return false
		case .Lambda:
			params := list_get(nd.a)
			for k := 0; k + 2 < len(params); k += 3 {
				_, dflt := param_split(params[k + 1])
				if dflt != 0 && !pr_is_pure_top_expr(st, dflt, enc_mi, is_nt) {
					return false
				}
			}
			return true
		case .Unary:
			if nd.op == .Not {
				return pr_is_prim_no_dunder(nd.a) && pr_is_pure_top_expr(st, nd.a, enc_mi, is_nt)
			}
			if nd.op == .Neg || nd.op == .Pos || nd.op == .Invert {
				return pr_is_numeric_no_dunder(nd.a) && pr_is_pure_top_expr(st, nd.a, enc_mi, is_nt)
			}
			return false
		case .Binary:
			if !pr_is_pure_top_expr(st, nd.a, enc_mi, is_nt) || !pr_is_pure_top_expr(st, nd.b, enc_mi, is_nt) {
				return false
			}
			#partial switch nd.op {
			case .Add, .Sub, .Mul:
				if pr_is_numeric_no_dunder(nd.a) && pr_is_numeric_no_dunder(nd.b) {
					return true
				}
				if nd.op == .Add && nd.type != TY_INVALID && (types[nd.type].kind == .Str || types[nd.type].kind == .Tuple || types[nd.type].kind == .List) {
					return true
				}
				return false
			case .Bit_Or, .Bit_And, .Bit_Xor:
				return pr_is_int_no_dunder(nd.a) && pr_is_int_no_dunder(nd.b)
			case .Shl, .Shr:
				return pr_is_int_no_dunder(nd.a) && nodes[nd.b].kind == .Int_Lit && !(.Big_Lit in nodes[nd.b].flags) && node_i64(nodes[nd.b]) >= 0 && node_i64(nodes[nd.b]) < 63
			case .Div, .Floor_Div, .Mod:
				if pr_is_numeric_no_dunder(nd.a) {
					if nodes[nd.b].kind == .Int_Lit && !(.Big_Lit in nodes[nd.b].flags) && node_i64(nodes[nd.b]) != 0 {
						return true
					}
				}
				return false
			}
			return false
		case .Bool_Op:
			return pr_is_prim_no_dunder(nd.a) && pr_is_pure_top_expr(st, nd.a, enc_mi, is_nt) && pr_is_pure_top_expr(st, nd.b, enc_mi, is_nt)
		case .If_Exp:
			return pr_is_prim_no_dunder(nd.a) && pr_is_pure_top_expr(st, nd.a, enc_mi, is_nt) && pr_is_pure_top_expr(st, nd.b, enc_mi, is_nt) && pr_is_pure_top_expr(st, nd.c, enc_mi, is_nt)
		case .Tuple_Display, .List_Display:
			for it in list_get(nd.a) {
				if nodes[it].kind == .Starred || !pr_is_pure_top_expr(st, it, enc_mi, is_nt) {
					return false
				}
			}
			return true
		case .Set_Display:
			for it in list_get(nd.a) {
				if nodes[it].kind == .Starred || !pr_is_hashable_pure(st, it, enc_mi) {
					return false
				}
			}
			return true
		case .Dict_Display:
			items := list_get(nd.a)
			for k := 0; k + 1 < len(items); k += 2 {
				if is_dict_unpack_key(items[k]) || !pr_is_hashable_pure(st, items[k], enc_mi) || !pr_is_pure_top_expr(st, items[k + 1], enc_mi, is_nt) {
					return false
				}
			}
			return true
		case .Attribute:
			if nd.d == ATTR_MODULE_CONST || nd.d == ATTR_SYS_ARGV {
				return true
			}
			// Reading an attribute on a native module inside CPython Lib (e.g. `_ast.AST`, `_operator.add`)
			// or a bound method on a freshly constructed pure frozenset/set/dict/list/tuple (`frozenset(kwlist).__contains__`).
			if source_is_combined && ld_in_lib(path_at(nd.pos)) {
				if _, mkind := pr_resolve_mod_idx(st, nd.a, nd.pos); mkind == .Native_Mod {
					return true
				}
			}
			if nodes[nd.a].kind == .Call && (nodes[nd.a].builtin == .Frozenset || nodes[nd.a].builtin == .Set ||
			   nodes[nd.a].builtin == .Dict || nodes[nd.a].builtin == .List || nodes[nd.a].builtin == .Tuple) &&
			   pr_is_pure_top_expr(st, nd.a, enc_mi, is_nt) {
				if intern_get(nd.b) == "__contains__" || intern_get(nd.b) == "get" {
					return true
				}
			}
			return false
		case .Call:
			args := list_get(nd.b)
			#partial switch nd.builtin {
			case .Closure:
				if nd.c == 0 && len(args) == 4 && nodes[args[0]].kind == .Name && nodes[args[0]].b != 0 &&
				   symbols[nodes[args[0]].b].kind == .Func &&
				   pr_is_pure_top_expr(st, args[1], enc_mi, is_nt) && pr_is_pure_top_expr(st, args[2], enc_mi, is_nt) && pr_is_pure_top_expr(st, args[3], enc_mi, is_nt) {
					ti := emf_tmpl_of_sym(nodes[args[0]].b)
					is_cb := ti >= 0 && ck_tmpls[ti].dyn_inst >= 0 && (ck_tmpls[ti].dyn_inst in st.cbody_of_inst)
					return !is_cb
				}
				return false
			case .Classmethod, .Staticmethod, .Property:
				if nd.c != 0 {
					return false
				}
				for a in args {
					if !pr_is_pure_top_expr(st, a, enc_mi, is_nt) {
						return false
					}
				}
				return len(args) >= 1
			case .Frozenset, .Set:
				if nd.c != 0 {
					return false
				}
				if len(args) == 0 {
					return true
				}
				if len(args) == 1 {
					a0 := nodes[args[0]]
					if a0.kind == .Str_Lit {
						return true
					}
					if a0.kind == .Tuple_Display || a0.kind == .List_Display || a0.kind == .Set_Display {
						for it in list_get(a0.a) {
							if nodes[it].kind == .Starred || !pr_is_hashable_pure(st, it, enc_mi) {
								return false
							}
						}
						return true
					}
				}
				return false
			case .Tuple, .List:
				if nd.c != 0 {
					return false
				}
				if len(args) == 0 {
					return true
				}
				if len(args) == 1 {
					a0 := nodes[args[0]]
					if a0.kind == .Str_Lit {
						return true
					}
					if a0.kind == .Tuple_Display || a0.kind == .List_Display || a0.kind == .Set_Display {
						for it in list_get(a0.a) {
							if nodes[it].kind == .Starred || !pr_is_pure_top_expr(st, it, enc_mi, is_nt) {
								return false
							}
						}
						return true
					}
				}
				return false
			case .Dict:
				if len(args) == 0 {
					kws := list_get(nd.c)
					for k := 0; k + 1 < len(kws); k += 2 {
						if kws[k] == 0 || !pr_is_pure_top_expr(st, kws[k + 1], enc_mi, is_nt) {
							return false
						}
					}
					return true
				}
				return false
			case .Bytes_Lit:
				return nd.c == 0 && len(args) == 1 && nodes[args[0]].kind == .Str_Lit
			case .Object_Cls:
				return nd.c == 0 && len(args) == 0
			case .Sentinel_Cls:
				if len(args) < 1 || nodes[args[0]].kind != .Str_Lit {
					return false
				}
				return nd.c == 0 && len(args) == 1
			case .Slice_Cls:
				if nd.c != 0 || len(args) < 1 || len(args) > 3 {
					return false
				}
				for a in args {
					if !pr_is_pure_top_expr(st, a, enc_mi, is_nt) {
						return false
					}
				}
				return true
			case .Type:
				return nd.c == 0 && len(args) == 1 && pr_is_pure_top_expr(st, args[0], enc_mi, is_nt)
			case .None:
				// Lazy module object handle (`__canopy_getmod_N()`) has no side effects when deferred.
				if nd.c == 0 && len(args) == 0 && nodes[nd.a].kind == .Name {
					if _, is_gm := pr_parse_getmod_idx(intern_get(nodes[nd.a].a)); is_gm {
						return true
					}
				}
				if lib_p, lib_n, is_lib := pr_call_lib_fn_info(st, nd); is_lib {
					if (strings.has_suffix(lib_p, "re/__init__.py") || strings.has_suffix(lib_p, "re\\__init__.py")) && lib_n == "compile" {
						if nd.c == 0 && (len(args) == 1 || len(args) == 2) && nodes[args[0]].kind == .Str_Lit {
							pat := intern_get(nodes[args[0]].a)
							pat_ok := (source_is_combined && ld_in_lib(path_at(nd.pos))) || pr_is_valid_simple_regex(pat)
							if pat_ok && (len(args) == 1 || (pr_is_int_no_dunder(args[1]) && pr_is_pure_top_expr(st, args[1], enc_mi, is_nt))) {
								return true
							}
						}
					} else if strings.has_suffix(lib_p, "collections/__init__.py") && lib_n == "namedtuple" &&
					          source_is_combined && (ld_in_lib(path_at(nd.pos)) || strings.contains(path_at(nd.pos), "site-packages")) {
						if len(args) == 2 && nodes[args[0]].kind == .Str_Lit {
							f_ok := nodes[args[1]].kind == .Str_Lit
							if !f_ok && (nodes[args[1]].kind == .Tuple_Display || nodes[args[1]].kind == .List_Display) {
								f_ok = true
								for it in list_get(nodes[args[1]].a) {
									if nodes[it].kind != .Str_Lit {
										f_ok = false
										break
									}
								}
							}
							kws_ok := true
							kws := list_get(nd.c)
							for k := 0; k + 1 < len(kws); k += 2 {
								if kws[k] == 0 || !pr_is_pure_top_expr(st, kws[k + 1], enc_mi, is_nt) {
									kws_ok = false
									break
								}
							}
							if f_ok && kws_ok {
								is_nt^ = true
								return true
							}
						}
					} else if strings.has_suffix(lib_p, "operator.py") && (lib_n == "attrgetter" || lib_n == "itemgetter" || lib_n == "methodcaller") {
						if nd.c == 0 && len(args) >= 1 {
							all_ok := true
							for a in args {
								if nodes[a].kind != .Str_Lit && nodes[a].kind != .Int_Lit {
									all_ok = false
									break
								}
							}
							if all_ok {
								return true
							}
						}
					}
				}
				return false
			}
		}
		return false
	}

	pr_is_skippable_target_sym :: proc(st: ^Prune_State, gsym: u32) -> bool {
		if gsym == 0 || symbols[gsym].kind != .Global {
			return false
		}
		if (gsym in st.rt_by_sym) || (gsym in st.rt_by_hidden) || (gsym in st.rt_by_prep_sym) {
			return false
		}
		gn := intern_get(symbols[gsym].name)
		if strings.has_prefix(gn, "__canopy_started_m") ||
		   strings.has_prefix(gn, "__canopy_bound_m") ||
		   strings.has_prefix(gn, "__canopy_modobj_") ||
		   strings.has_prefix(gn, "__canopy_bases") ||
		   strings.has_prefix(gn, "__canopy_prep") ||
		   strings.has_prefix(gn, "__canopy_cls") ||
		   strings.has_prefix(gn, "__canopy_cbody") ||
		   strings.has_prefix(gn, "__canopy_dc") {
			return false
		}
		dn := pr_display_text(symbols[gsym].name)
		switch dn {
		case "__name__", "__file__", "__package__", "__spec__", "__path__", "__loader__":
			return false
		}
		return true
	}

	// Index pure top-level / module-init bindings (closures, re-exports, constants, pure containers,
	// re.compile, operator.*getter, stdlib namedtuple, etc.), including inside top-level `if`/`try`.
	index_pure_top_stmts :: proc(st: ^Prune_State, block: []u32, enc_init: int, enc_mi: int) -> bool {
		added := false
		for idx := 0; idx < len(block); idx += 1 {
			s := block[idx]
			if _, is_rt_s := st.rt_deferred_stmt[s]; is_rt_s {
				continue
			}
			if _, is_ra := st.rt_alias_stmt[s]; is_ra {
				continue
			}
			if _, already := st.deferred_closure_stmt[s]; already {
				continue
			}
			nd := nodes[s]
			if nd.kind == .If {
				if index_pure_top_stmts(st, list_get(nd.b), enc_init, enc_mi) { added = true }
				if index_pure_top_stmts(st, list_get(nd.c), enc_init, enc_mi) { added = true }
				continue
			}
			if nd.kind == .Try {
				if index_pure_top_stmts(st, list_get(nd.a), enc_init, enc_mi) { added = true }
				for h in list_get(nd.b) {
					if index_pure_top_stmts(st, list_get(nodes[h].c), enc_init, enc_mi) { added = true }
				}
				if index_pure_top_stmts(st, list_get(nd.c), enc_init, enc_mi) { added = true }
				if index_pure_top_stmts(st, list_get(nd.d), enc_init, enc_mi) { added = true }
				continue
			}
			lhs_node: u32 = 0
			rhs_node: u32 = 0
			if nd.kind == .Assign && nd.c == 0 {
				lhs_node = nd.a
				rhs_node = nd.b
			} else if nd.kind == .Ann_Assign && nd.c != 0 {
				lhs_node = nd.a
				rhs_node = nd.c
			} else {
				continue
			}
			if nodes[lhs_node].kind != .Name || nodes[lhs_node].b == 0 {
				continue
			}
			gsym := nodes[lhs_node].b
			if !pr_is_skippable_target_sym(st, gsym) {
				continue
			}
			// Track `runtime_checkable` and `inspect.getmembers` aliases.
			rhs := nodes[rhs_node]
			if rhs.kind == .Name && rhs.b != 0 && rhs.b != gsym && !(.Maybe_Unbound in rhs.flags) {
				rsym := symbols[rhs.b]
				if rsym.kind == .Func {
					ti := emf_tmpl_of_sym(rhs.b)
					if ti >= 0 && ck_tmpls[ti].dyn_inst >= 0 {
						if pr_is_lib_runtime_checkable(ck_tmpls[ti].dyn_inst) {
							st.rc_alias_syms[gsym] = true
						}
						if pr_is_lib_inspect_getmembers(ck_tmpls[ti].dyn_inst) {
							st.gm_alias_syms[gsym] = true
						}
					}
				} else if rsym.kind == .Global {
					if st.rc_alias_syms[rhs.b] {
						st.rc_alias_syms[gsym] = true
					}
					if st.gm_alias_syms[rhs.b] {
						st.gm_alias_syms[gsym] = true
					}
				}
			}
			is_nt := false
			if !pr_is_pure_top_expr(st, rhs_node, enc_mi, &is_nt) {
				continue
			}
			st.deferred_closure_stmt[s] = gsym
			st.stmt_enclosing_init[s] = enc_init
			lst := st.deferred_by_sym[gsym]
			if lst.allocator.procedure == nil {
				lst.allocator = context.temp_allocator
			}
			append(&lst, s)
			// In cyclic dynamic modules, `ld_expand_dynamic` emits `__canopy_bound_m<TAG>_<name> = True`
			// immediately after the assignment; pair it with `gsym` so both survive or prune together.
			if idx + 1 < len(block) {
				ns := block[idx + 1]
				nnd := nodes[ns]
				if nnd.kind == .Assign && nnd.c == 0 && nodes[nnd.a].kind == .Name && nodes[nnd.b].kind == .Bool_Lit {
					bname := intern_get(nodes[nnd.a].a)
					if strings.has_prefix(bname, "__canopy_bound_m") &&
					   strings.has_suffix(bname, pr_display_text(symbols[gsym].name)) {
						st.deferred_closure_stmt[ns] = gsym
						st.stmt_enclosing_init[ns] = enc_init
						append(&lst, ns)
					}
				}
			}
			st.deferred_by_sym[gsym] = lst
			if is_nt {
				st.deferred_namedtuple_syms[gsym] = true
			}
			s_mi := enc_mi if enc_mi >= 0 else pr_mod_of_pos(st, nd.pos)
			if s_mi >= 0 {
				mlst := st.deferred_by_mod[s_mi]
				if mlst.allocator.procedure == nil {
					mlst.allocator = context.temp_allocator
				}
				append(&mlst, gsym)
				st.deferred_by_mod[s_mi] = mlst
			}
			added = true
		}
		return added
	}
	for {
		any_added := index_pure_top_stmts(st, stmts, -1, -1)
		for ii in 0 ..< len(ck_insts) {
			if !st.inst_orig_used[ii] {
				continue
			}
			fn := nodes[ck_insts[ii].node]
			if fn.kind == .Func_Def && strings.has_prefix(intern_get(fn.a), "__canopy_init_m") {
				mi_init := st.mi_of_init_inst[ii]
				if index_pure_top_stmts(st, list_get(fn.c), ii, mi_init) {
					any_added = true
				}
			}
		}
		if !any_added {
			break
		}
	}

	// Classify which dynamic modules (`__canopy_init_m*`) have pure top-level initialization
	// (only pure bindings, pure classes, pure defs, `__canopy_mkmod`, and imports of pure-init modules).
	pr_is_init_call_stmt :: proc(st: ^Prune_State, s: u32) -> (int, bool) {
		nd := nodes[s]
		if nd.kind != .Expr_Stmt {
			return -1, false
		}
		cn := nodes[nd.a]
		if cn.kind != .Call || cn.builtin != .None || cn.d != 0 || cn.c != 0 || len(list_get(cn.b)) != 0 {
			return -1, false
		}
		if nodes[cn.a].kind != .Name || nodes[cn.a].b == 0 {
			return -1, false
		}
		ii := emf_inst_index(nodes[cn.a].b)
		if ii < 0 {
			return -1, false
		}
		if mi, ok := st.mi_of_init_inst[ii]; ok {
			return mi, true
		}
		return -1, false
	}

	pr_block_is_pure_init :: proc(st: ^Prune_State, block: []u32, enc_mi: int) -> bool {
		for s in block {
			if _, is_rt := st.rt_deferred_stmt[s]; is_rt {
				continue
			}
			if _, is_def := st.deferred_closure_stmt[s]; is_def {
				continue
			}
			if rc_idx, is_ra := st.rt_alias_stmt[s]; is_ra && st.rt_classes[rc_idx].pure_prunable {
				continue
			}
			nd := nodes[s]
			#partial switch nd.kind {
			case .Pass, .Import, .Import_From, .Func_Def, .Class_Def:
				continue
			case .Expr_Stmt:
				#partial switch nodes[nd.a].kind {
				case .Str_Lit, .Int_Lit, .Float_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit:
					continue
				}
				// `__canopy_mkmod(...)` registers module in sys.modules (pure unless sys.modules is observed).
				cn := nodes[nd.a]
				if cn.kind == .Call && (cn.builtin == .Mod_New || (nodes[cn.a].kind == .Name && intern_get(nodes[cn.a].a) == "__canopy_mkmod")) {
					continue
				}
				if target_mi, is_ic := pr_is_init_call_stmt(st, s); is_ic {
					if target_mi >= 0 && target_mi < len(st.mod_init_pure) && st.mod_init_pure[target_mi] {
						continue
					}
				}
				return false
			case .If:
				is_nt := false
				if !pr_is_prim_no_dunder(nd.a) || !pr_is_pure_top_expr(st, nd.a, enc_mi, &is_nt) {
					return false
				}
				if !pr_block_is_pure_init(st, list_get(nd.b), enc_mi) || !pr_block_is_pure_init(st, list_get(nd.c), enc_mi) {
					return false
				}
				continue
			case .Try:
				// `try: <pure or ImportError-only> except ImportError: <pure>` (standard C-accelerator fallback).
				catches_imp := false
				handlers_pure := true
				for h in list_get(nd.b) {
					hn := nodes[h]
					if hn.a == 0 {
						catches_imp = true
					} else if nodes[hn.a].kind == .Name {
						et := pr_display_text(nodes[hn.a].a)
						if et == "ImportError" || et == "ModuleNotFoundError" || et == "Exception" {
							catches_imp = true
						}
					}
					if !pr_block_is_pure_init(st, list_get(hn.c), enc_mi) {
						handlers_pure = false
						break
					}
				}
				if !handlers_pure || !pr_block_is_pure_init(st, list_get(nd.c), enc_mi) || !pr_block_is_pure_init(st, list_get(nd.d), enc_mi) {
					return false
				}
				try_ok := true
				for ts in list_get(nd.a) {
					if pr_block_is_pure_init(st, []u32{ts}, enc_mi) {
						continue
					}
					// Allow `raise ImportError(...)` inside a try that catches ImportError.
					tnd := nodes[ts]
					if catches_imp && tnd.kind == .Raise && tnd.a != 0 && nodes[tnd.a].kind == .Call &&
					   nodes[nodes[tnd.a].a].kind == .Name {
						et := pr_display_text(nodes[nodes[tnd.a].a].a)
						if et == "ImportError" || et == "ModuleNotFoundError" {
							continue
						}
					}
					try_ok = false
					break
				}
				if !try_ok {
					return false
				}
				continue
			case:
				return false
			}
		}
		return true
	}

	// Fixed-point bottom-up computation of `mod_init_pure`.
	for {
		any_pure := false
		for mi in 1 ..< len(ld_modules) {
			if st.mod_init_pure[mi] {
				continue
			}
			rec := ld_modules[mi]
			if !rec.dyn || rec.has_dyn_attrs || rec.self_replaced || ld_in_cycle(mi) {
				continue
			}
			ii, has_init := st.init_inst_of_mi[mi]
			if !has_init || !st.inst_orig_used[ii] {
				continue
			}
			fstmts := list_get(nodes[ck_insts[ii].node].c)
			if len(fstmts) < 2 {
				continue
			}
			body_stmts: []u32
			if len(fstmts) == 2 {
				body_stmts = nil
			} else if len(fstmts) == 3 && nodes[fstmts[2]].kind == .Try {
				body_stmts = list_get(nodes[fstmts[2]].a)
			} else {
				continue
			}
			if pr_block_is_pure_init(st, body_stmts, mi) {
				st.mod_init_pure[mi] = true
				any_pure = true
			}
		}
		if !any_pure {
			break
		}
	}

	// Index deferrable pure-init import calls (`__canopy_init_mN()`) in `top_stmts` and `__canopy_init_m*` bodies.
	index_pure_imports :: proc(st: ^Prune_State, block: []u32, enc_init: int) {
		for s in block {
			if target_mi, is_ic := pr_is_init_call_stmt(st, s); is_ic {
				if target_mi > 0 && target_mi < len(st.mod_init_pure) && st.mod_init_pure[target_mi] {
					st.deferred_import_stmt[s] = target_mi
					st.stmt_enclosing_init[s] = enc_init
					lst := st.deferred_import_by_mi[target_mi]
					if lst.allocator.procedure == nil {
						lst.allocator = context.temp_allocator
					}
					append(&lst, s)
					st.deferred_import_by_mi[target_mi] = lst
				}
				continue
			}
			nd := nodes[s]
			if nd.kind == .If {
				index_pure_imports(st, list_get(nd.b), enc_init)
				index_pure_imports(st, list_get(nd.c), enc_init)
			} else if nd.kind == .Try {
				index_pure_imports(st, list_get(nd.a), enc_init)
				for h in list_get(nd.b) {
					index_pure_imports(st, list_get(nodes[h].c), enc_init)
				}
				index_pure_imports(st, list_get(nd.c), enc_init)
				index_pure_imports(st, list_get(nd.d), enc_init)
			}
		}
	}
	index_pure_imports(st, stmts, -1)
	for ii in 0 ..< len(ck_insts) {
		if !st.inst_orig_used[ii] {
			continue
		}
		fn := nodes[ck_insts[ii].node]
		if fn.kind == .Func_Def && strings.has_prefix(intern_get(fn.a), "__canopy_init_m") {
			index_pure_imports(st, list_get(fn.c), ii)
		}
	}

	// Index module-level globals that exclusively hold module objects (e.g. `builtins = __canopy_natmod_builtins`).
	non_mod_globals := make(map[u32]bool, 64, context.temp_allocator)
	scan_mod_globals :: proc(st: ^Prune_State, non_mod: ^map[u32]bool, block: []u32) {
		for s in block {
			nd := nodes[s]
			if nd.kind == .If {
				scan_mod_globals(st, non_mod, list_get(nd.b))
				scan_mod_globals(st, non_mod, list_get(nd.c))
			} else if nd.kind == .Try {
				scan_mod_globals(st, non_mod, list_get(nd.a))
				for h in list_get(nd.b) {
					scan_mod_globals(st, non_mod, list_get(nodes[h].c))
				}
				scan_mod_globals(st, non_mod, list_get(nd.c))
				scan_mod_globals(st, non_mod, list_get(nd.d))
			} else if nd.kind == .Assign && nd.c == 0 && nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 &&
			          symbols[nodes[nd.a].b].kind == .Global {
				gsym := nodes[nd.a].b
				if pr_is_module_obj_expr(nil, nd.b) {
					if !non_mod^[gsym] {
						st.mod_global_syms[gsym] = true
					}
				} else {
					non_mod^[gsym] = true
					delete_key(&st.mod_global_syms, gsym)
				}
			}
		}
	}
	scan_mod_globals(st, &non_mod_globals, stmts)
	for ii in 0 ..< len(ck_insts) {
		if !st.inst_orig_used[ii] {
			continue
		}
		fn := nodes[ck_insts[ii].node]
		if fn.kind == .Func_Def && strings.has_prefix(intern_get(fn.a), "__canopy_init_m") {
			scan_mod_globals(st, &non_mod_globals, pr_init_body_stmts(ck_insts[ii].node))
		}
	}

	// Index module-level constant string lists/tuples (e.g. `_typing_names = ["Any", ...]`)
	// that are assigned once and never mutated, for `for name in CONST_LIST: getattr(mod, name)`.
	bad_str_lists := make(map[u32]bool, 32, context.temp_allocator)
	mut_str_lists := make(map[u32]bool, 32, context.temp_allocator)
	scan_const_str_lists :: proc(st: ^Prune_State, bad: ^map[u32]bool, mut_map: ^map[u32]bool, block: []u32, is_top_layer: bool) {
		for s in block {
			nd := nodes[s]
			if nd.kind == .Assign && nd.c == 0 && nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 &&
			   symbols[nodes[nd.a].b].kind == .Global && symbols[nodes[nd.a].b].glob == 0 {
				gsym := nodes[nd.a].b
				if is_top_layer && nd.b != 0 && nodes[nd.b].kind == .None_Lit {
					mi := pr_mod_of_pos(st, nd.pos)
					if mi > 0 && mi < len(ld_modules) && ld_modules[mi].dyn {
						continue
					}
				}
				rhs := nodes[nd.b]
				if (rhs.kind == .List_Display || rhs.kind == .Tuple_Display || rhs.kind == .Set_Display) && !bad^[gsym] {
					items := list_get(rhs.a)
					all_str := len(items) > 0
					for it in items {
						if nodes[it].kind != .Str_Lit {
							all_str = false
							break
						}
					}
					if all_str && !(gsym in st.const_str_lists) {
						st.const_str_lists[gsym] = rhs.a
						if rhs.kind != .Tuple_Display {
							mut_map^[gsym] = true
						}
					} else {
						bad^[gsym] = true
						delete_key(&st.const_str_lists, gsym)
						delete_key(mut_map, gsym)
					}
				} else {
					bad^[gsym] = true
					delete_key(&st.const_str_lists, gsym)
					delete_key(mut_map, gsym)
				}
			}
		}
	}
	scan_const_str_lists(st, &bad_str_lists, &mut_str_lists, stmts, true)
	for ii in 0 ..< len(ck_insts) {
		if !st.inst_orig_used[ii] {
			continue
		}
		fn := nodes[ck_insts[ii].node]
		if fn.kind == .Func_Def && strings.has_prefix(intern_get(fn.a), "__canopy_init_m") {
			scan_const_str_lists(st, &bad_str_lists, &mut_str_lists, pr_init_body_stmts(ck_insts[ii].node), false)
		}
	}
	// Disqualify any mutable candidate (List_Display/Set_Display) that is ever mutated or escaped,
	// and any candidate that is reassigned inside a nested block or function.
	if len(st.const_str_lists) > 0 {
		assign_cnt := make(map[u32]int, len(st.const_str_lists), context.temp_allocator)
		for ni in 1 ..< len(nodes) {
			nd := nodes[ni]
			#partial switch nd.kind {
			case .Assign:
				if nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 && (nodes[nd.a].b in st.const_str_lists) {
					if !(.Global_Target in nodes[nd.a].flags) && nd.b != 0 && nodes[nd.b].kind == .None_Lit {
						mi := pr_mod_of_pos(st, nd.pos)
						if mi > 0 && mi < len(ld_modules) && ld_modules[mi].dyn {
							continue
						}
					}
					assign_cnt[nodes[nd.a].b] += 1
					if assign_cnt[nodes[nd.a].b] > 1 {
						delete_key(&st.const_str_lists, nodes[nd.a].b)
					}
				}
			case .Aug_Assign:
				if nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 && (nodes[nd.a].b in st.const_str_lists) {
					delete_key(&st.const_str_lists, nodes[nd.a].b)
				}
			case .Attribute, .Subscript:
				if nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 && mut_str_lists[nodes[nd.a].b] {
					delete_key(&st.const_str_lists, nodes[nd.a].b)
				}
			case .Call:
				if nd.builtin != .Mod_Set {
					for arg in list_get(nd.b) {
						if nodes[arg].kind == .Name && nodes[arg].b != 0 && mut_str_lists[nodes[arg].b] {
							delete_key(&st.const_str_lists, nodes[arg].b)
						}
					}
					kws := list_get(nd.c)
					for k := 1; k < len(kws); k += 2 {
						if nodes[kws[k]].kind == .Name && nodes[kws[k]].b != 0 && mut_str_lists[nodes[kws[k]].b] {
							delete_key(&st.const_str_lists, nodes[kws[k]].b)
						}
					}
				}
			}
		}
	}

	// Index module-level single-assigned constant string globals (e.g. `_GIBBERISH = "..."`,
	// `_FIELDS = "__dataclass_fields__"`) for constant `getattr(obj, CONST_STR)`.
	bad_str_globs := make(map[u32]bool, 32, context.temp_allocator)
	scan_const_str_globs :: proc(st: ^Prune_State, bad: ^map[u32]bool, block: []u32, is_top_layer: bool) {
		for s in block {
			nd := nodes[s]
			if nd.kind == .Assign && nd.c == 0 && nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 &&
			   symbols[nodes[nd.a].b].kind == .Global && symbols[nodes[nd.a].b].glob == 0 {
				gsym := nodes[nd.a].b
				if is_top_layer && nd.b != 0 && nodes[nd.b].kind == .None_Lit {
					mi := pr_mod_of_pos(st, nd.pos)
					if mi > 0 && mi < len(ld_modules) && ld_modules[mi].dyn {
						continue
					}
				}
				if nodes[nd.b].kind == .Str_Lit && !bad^[gsym] && !(gsym in st.const_str_globals) {
					st.const_str_globals[gsym] = nodes[nd.b].a
				} else {
					bad^[gsym] = true
					delete_key(&st.const_str_globals, gsym)
				}
			}
		}
	}
	scan_const_str_globs(st, &bad_str_globs, stmts, true)
	for ii in 0 ..< len(ck_insts) {
		if !st.inst_orig_used[ii] {
			continue
		}
		fn := nodes[ck_insts[ii].node]
		if fn.kind == .Func_Def && strings.has_prefix(intern_get(fn.a), "__canopy_init_m") {
			scan_const_str_globs(st, &bad_str_globs, pr_init_body_stmts(ck_insts[ii].node), false)
		}
	}
	if len(st.const_str_globals) > 0 {
		assign_cnt := make(map[u32]int, len(st.const_str_globals), context.temp_allocator)
		for ni in 1 ..< len(nodes) {
			nd := nodes[ni]
			if nd.kind == .Assign && nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 && (nodes[nd.a].b in st.const_str_globals) {
				if !(.Global_Target in nodes[nd.a].flags) && nd.b != 0 && nodes[nd.b].kind == .None_Lit {
					mi := pr_mod_of_pos(st, nd.pos)
					if mi > 0 && mi < len(ld_modules) && ld_modules[mi].dyn {
						continue
					}
				}
				assign_cnt[nodes[nd.a].b] += 1
				if assign_cnt[nodes[nd.a].b] > 1 {
					delete_key(&st.const_str_globals, nodes[nd.a].b)
				}
			} else if nd.kind == .Aug_Assign && nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 {
				delete_key(&st.const_str_globals, nodes[nd.a].b)
			}
		}
	}

	// Detect write-only module `__dict__` aliases (`d = mod.__dict__` followed only by `d[k] = v`
	// and optional `del d`, e.g. `inspect.py` populating `CO_*` constants) so writing into a module's
	// own namespace does not mark the entire module opaque and keep unrelated exports alive.
	dict_cand_stmts := make(map[u32]u32, 16, context.temp_allocator) // sym -> Assign stmt node
	dict_cand_bad := make(map[u32]bool, 16, context.temp_allocator)
	for ni in 1 ..< len(nodes) {
		nd := nodes[ni]
		if nd.kind == .Assign && nd.c == 0 && nd.a != 0 && nd.b != 0 &&
		   nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 && int(nodes[nd.a].b) < len(symbols) &&
		   symbols[nodes[nd.a].b].kind == .Global && symbols[nodes[nd.a].b].glob == 0 {
			gsym := nodes[nd.a].b
			rhs := nodes[nd.b]
			if rhs.kind == .None_Lit {
				continue
			}
			if rhs.kind == .Attribute && rhs.b == st.dict_id && pr_is_module_obj_expr(st, rhs.a) {
				if prev, dup := dict_cand_stmts[gsym]; dup && prev != u32(ni) {
					dict_cand_bad[gsym] = true
				} else {
					dict_cand_stmts[gsym] = u32(ni)
				}
			} else {
				dict_cand_bad[gsym] = true
			}
		}
	}
	for gsym in dict_cand_bad {
		delete_key(&dict_cand_stmts, gsym)
	}
	if len(dict_cand_stmts) > 0 {
		// Mark every Name node ID that appears in a provably write-only position for a candidate sym.
		allowed_name_nodes := make(map[u32]bool, 64, context.temp_allocator)
		for ni in 1 ..< len(nodes) {
			nd := nodes[ni]
			#partial switch nd.kind {
			case .Assign:
				if nd.c == 0 && nd.a != 0 {
					an := nodes[nd.a]
					if an.kind == .Name && an.b != 0 && (an.b in dict_cand_stmts) {
						if dict_cand_stmts[an.b] == u32(ni) || (nd.b != 0 && nodes[nd.b].kind == .None_Lit) {
							allowed_name_nodes[nd.a] = true
						}
					} else if an.kind == .Subscript && an.a != 0 && nodes[an.a].kind == .Name &&
					          nodes[an.a].b != 0 && (nodes[an.a].b in dict_cand_stmts) {
						allowed_name_nodes[an.a] = true
					}
				}
			case .Del:
				for t in list_get(nd.a) {
					if nodes[t].kind == .Name && nodes[t].b != 0 && (nodes[t].b in dict_cand_stmts) {
						allowed_name_nodes[t] = true
					}
				}
			case .Call:
				// Ignore synthetic `__canopy_mod_set(m, "d", d)` if `d` is deleted before module finishes.
				if nd.builtin == .Mod_Set {
					args := list_get(nd.b)
					if len(args) == 3 && nodes[args[2]].kind == .Name && nodes[args[2]].b != 0 && (nodes[args[2]].b in dict_cand_stmts) {
						allowed_name_nodes[args[2]] = true
					}
				}
			}
		}
		// Any occurrence of a candidate sym outside `allowed_name_nodes` disqualifies it.
		for ni in 1 ..< len(nodes) {
			nd := nodes[ni]
			if nd.kind == .Name && nd.b != 0 && (nd.b in dict_cand_stmts) {
				if !allowed_name_nodes[u32(ni)] {
					dict_cand_bad[nd.b] = true
				}
			}
		}
		for gsym, stmt_id in dict_cand_stmts {
			if !dict_cand_bad[gsym] {
				st.write_only_mod_dict[stmt_id] = true
			}
		}
	}
}

pr_parse_getmod_idx :: proc(name: string) -> (int, bool) {
	if !strings.has_prefix(name, "__canopy_getmod_") {
		return -1, false
	}
	rest := name[len("__canopy_getmod_"):]
	if len(rest) == 0 {
		return -1, false
	}
	val := 0
	for i in 0 ..< len(rest) {
		c := rest[i]
		if c < '0' || c > '9' {
			return -1, false
		}
		val = val * 10 + int(c - '0')
	}
	return val, true
}

// Indexes `__canopy_getmod_N()` functions so `__canopy_mod_set` exports of prunable
// functions/classes are deferred until their name is accessed or their module becomes opaque.
pr_index_mod_objs :: proc(st: ^Prune_State) {
	for ii in 0 ..< len(ck_insts) {
		if !st.inst_orig_used[ii] {
			continue
		}
		fn := nodes[ck_insts[ii].node]
		if fn.kind != .Func_Def {
			continue
		}
		mi, ok := pr_parse_getmod_idx(intern_get(fn.a))
		if !ok {
			continue
		}
		fn_stmts := list_get(fn.c)
		if len(fn_stmts) < 1 || nodes[fn_stmts[0]].kind != .If {
			continue
		}
		if_node := fn_stmts[0]
		mo_idx := len(st.mod_objs)
		mo := Prune_Mod_Obj {
			inst_idx   = ii,
			mod_idx    = mi,
			if_node    = if_node,
			skip_stmts = make(map[int]bool, 16, context.temp_allocator),
		}
		mo.entries.allocator = context.temp_allocator
		stmts := list_get(nodes[if_node].b)
		for s, si in stmts {
			sn := nodes[s]
			if sn.kind != .Expr_Stmt {
				continue
			}
			cn := nodes[sn.a]
			if cn.kind != .Call || cn.builtin != .Mod_Set {
				continue
			}
			args := list_get(cn.b)
			if len(args) != 3 || nodes[args[1]].kind != .Str_Lit || nodes[args[2]].kind != .Name || nodes[args[2]].b == 0 {
				continue
			}
			kname := nodes[args[1]].a
			ktxt := intern_get(kname)
			// Compiler-internal lifted closures/class bodies (`__canopy_fn*`, `__canopy_cbody*`,
			// `__canopy_cdef*`) are not real Python module attributes and must never be kept alive
			// (even if their module object is created or marked opaque).
			if strings.has_prefix(ktxt, "__canopy_fn") ||
			   strings.has_prefix(ktxt, "__canopy_cbody") ||
			   strings.has_prefix(ktxt, "__canopy_cdef") {
				mo.skip_stmts[si] = true
				continue
			}
			// Only keep module-protocol dunders unconditionally; ordinary dunder-named functions
			// (like `importlib._bootstrap.__import__`) are only reachable via explicit access or opacity.
			switch ktxt {
			case "__getattr__", "__dir__", "__all__", "__annotations__", "__annotate__",
			     "__warningregistry__", "__name__", "__doc__", "__package__", "__loader__",
			     "__spec__", "__file__", "__cached__", "__path__":
				continue
			}
			vsym := nodes[args[2]].b
			sym := symbols[vsym]
			deferrable := false
			#partial switch sym.kind {
			case .Func, .Class:
				deferrable = true
			case .Global:
				if (vsym in st.rt_by_sym) || (vsym in st.rt_by_hidden) || (vsym in st.slot_tmpls_of_sym) || (vsym in st.deferred_by_sym) {
					deferrable = true
				}
			}
			if !deferrable {
				continue
			}
			append(&mo.entries, Prune_Mod_Entry{stmt_idx = si, key_name = kname, val_sym = vsym})
			mo.skip_stmts[si] = true
		}
		// Only `self_replaced` modules are unconditionally opaque; `has_dyn_attrs` modules
		// become opaque dynamically iff reachable code actually reads/reflects on their namespace
		// (non-write-only `mod.__dict__`/`globals()`, `dir(mod)`, `getattr(mod, non_const)`, `import *`).
		if mi >= 0 && mi < len(ld_modules) && ld_modules[mi].self_replaced {
			mo.opaque = true
		}
		st.mod_obj_of_inst[ii] = mo_idx
		st.mod_obj_by_mi[mi] = mo_idx
		append(&st.mod_objs, mo)
	}
}

pr_mark_all_mods_opaque :: proc(st: ^Prune_State) {
	if !st.all_mods_opaque {
		if st.log != nil {
			st.log.all_mods_opaque = true
			return
		}
		st.all_mods_opaque = true
		st.changed = true
	}
}

pr_mark_mod_init_demanded :: proc(st: ^Prune_State, mi: int) {
	if mi <= 0 || mi >= len(st.mod_init_demanded) {
		return
	}
	if !st.mod_init_demanded[mi] {
		if st.log != nil {
			append(&st.log.mod_init_demanded, mi)
			return
		}
		st.mod_init_demanded[mi] = true
		st.changed = true
	}
}

pr_mark_live_globals_all :: proc(st: ^Prune_State) {
	if !st.live_globals_all {
		if st.log != nil {
			st.log.live_globals_all = true
			return
		}
		st.live_globals_all = true
		st.changed = true
	}
}

pr_mark_sys_modules_dyn :: proc(st: ^Prune_State) {
	if !st.sys_modules_dyn {
		if st.log != nil {
			st.log.sys_modules_dyn = true
			return
		}
		st.sys_modules_dyn = true
		st.changed = true
	}
}

pr_mark_get_ann_eval_str :: proc(st: ^Prune_State) {
	if !st.get_ann_eval_str {
		if st.log != nil {
			st.log.get_ann_eval_str = true
			return
		}
		st.get_ann_eval_str = true
		st.changed = true
	}
}

pr_rt_hierarchy_has_dataclass :: proc(st: ^Prune_State, rc_idx: int, depth := 0) -> bool {
	if rc_idx < 0 || rc_idx >= len(st.rt_classes) || depth > 16 {
		return false
	}
	if st.rt_classes[rc_idx].has_dataclass_deco {
		return true
	}
	for sub in st.rt_classes[rc_idx].sub_rts {
		if pr_rt_hierarchy_has_dataclass(st, sub, depth + 1) {
			return true
		}
	}
	return false
}

// True when reading `recv.__doc__` could invoke `dataclasses._AutoDocstring.__get__`.
// Module objects, Python functions, attributes of native C modules, `self` inside a
// non-dataclass runtime class hierarchy, and CPython Lib function-wrapper doc-copy
// helpers cannot trigger `_AutoDocstring.__get__`.
pr_can_be_dataclass_doc_target :: proc(st: ^Prune_State, recv: u32, pos: u32) -> bool {
	if recv == 0 || st.in_dc_process_class || st.in_doc_copy_fn {
		return false
	}
	if !pr_may_be_user_obj(nodes[recv].type) {
		return false
	}
	_, mkind := pr_resolve_mod_idx(st, recv, pos)
	if mkind != .Unknown || pr_is_module_obj_expr(st, recv) {
		return false
	}
	rn := nodes[recv]
	if rn.kind == .Name && rn.b != 0 {
		sym := symbols[rn.b]
		if sym.kind == .Func {
			return false
		}
		if sym.kind == .Global && (rn.b in st.slot_tmpls_of_sym) {
			return false
		}
		if st.cur_rt_cls >= 0 && st.cur_self_name != 0 && rn.a == st.cur_self_name {
			if !pr_rt_hierarchy_has_dataclass(st, st.cur_rt_cls) {
				return false
			}
		}
	} else if rn.kind == .Attribute {
		_, rmk := pr_resolve_mod_idx(st, rn.a, pos)
		if rmk == .Native_Mod {
			return false
		}
	}
	return true
}

pr_mark_doc_attr_read :: proc(st: ^Prune_State) {
	if !st.doc_attr_read {
		if st.log != nil {
			st.log.doc_attr_read = true
			return
		}
		st.doc_attr_read = true
		st.changed = true
	}
}

pr_mark_mod_escaped :: proc(st: ^Prune_State, mi: int) {
	pr_mark_mod_init_demanded(st, mi)
	if mo_idx, ok := st.mod_obj_by_mi[mi]; ok {
		pr_mark_inst(st, st.mod_objs[mo_idx].inst_idx)
		if !st.mod_objs[mo_idx].escaped {
			if st.log != nil {
				append(&st.log.mod_escaped, mi)
				return
			}
			st.mod_objs[mo_idx].escaped = true
			st.changed = true
		}
	}
}

pr_mark_mod_attr :: proc(st: ^Prune_State, mi: int, attr: u32) {
	pr_mark_mod_init_demanded(st, mi)
	if mo_idx, ok := st.mod_obj_by_mi[mi]; ok {
		pr_mark_inst(st, st.mod_objs[mo_idx].inst_idx)
	}
	if mi < 0 || attr == 0 {
		return
	}
	key := ck_ckey(mi, attr)
	if !st.mod_dyn_attrs[key] {
		if st.log != nil {
			append(&st.log.mod_attrs, Prune_Cls_Attr{cid = mi, attr = attr})
			return
		}
		st.mod_dyn_attrs[key] = true
		st.changed = true
	}
}

pr_mark_mod_opaque :: proc(st: ^Prune_State, mi: int) {
	pr_mark_mod_init_demanded(st, mi)
	if mo_idx, ok := st.mod_obj_by_mi[mi]; ok {
		if !st.mod_objs[mo_idx].opaque {
			if st.log != nil {
				append(&st.log.mod_opaque, mi)
				return
			}
			st.mod_objs[mo_idx].opaque = true
			st.mod_objs[mo_idx].escaped = true
			st.changed = true
		}
	} else if mi >= 0 && mi < len(st.mod_opaque_propagated) && !st.mod_opaque_propagated[mi] {
		if st.log != nil {
			append(&st.log.mod_opaque, mi)
			return
		}
		st.mod_opaque_propagated[mi] = true
		for gsym in st.deferred_by_mod[mi] {
			pr_mark_deferred_sym(st, gsym)
		}
		st.changed = true
	}
}

// Marks Warning-subclass exports in loaded modules for `_py_warnings._getcategory(category)`
// without marking unrelated stdlib/third-party modules opaque.
pr_mark_warning_exports :: proc(st: ^Prune_State) {
	if st.warning_exports_marked {
		return
	}
	if st.log != nil {
		st.log.warning_exports = true
		return
	}
	st.warning_exports_marked = true
	for &mo in st.mod_objs {
		if mo.opaque {
			continue
		}
		for &e in mo.entries {
			if e.live {
				continue
			}
			kn := intern_get(e.key_name)
			if strings.contains(kn, "Warning") {
				pr_mark_global_attr(st, e.key_name)
			}
		}
	}
	st.changed = true
}

pr_mark_mod_prefix_opaque :: proc(st: ^Prune_State, pfx: string) {
	if st.log != nil {
		append(&st.log.mod_prefix_opaque, pfx)
		return
	}
	for &mo in st.mod_objs {
		if mo.opaque || mo.mod_idx < 0 || mo.mod_idx >= len(ld_modules) {
			continue
		}
		if strings.has_prefix(ld_modules[mo.mod_idx].name_text, pfx) {
			mo.opaque = true
			st.changed = true
		}
	}
}

pr_mark_dataclass_mods_opaque :: proc(st: ^Prune_State) {
	if st.dataclass_mods_opaque {
		return
	}
	if st.log != nil {
		st.log.dataclass_mods_opaque = true
		return
	}
	st.dataclass_mods_opaque = true
	dc_id := intern("dataclass")
	dcs_id := intern("dataclasses")
	attr_id := intern("attr")
	attrs_id := intern("attrs")
	for &mo in st.mod_objs {
		if mo.opaque || mo.mod_idx < 0 || mo.mod_idx >= len(ld_modules) {
			continue
		}
		rec := ld_modules[mo.mod_idx]
		is_user := !ld_in_lib(rec.path) && !strings.contains(rec.path, "site-packages")
		uses_dc := is_user || (dc_id in rec.rename) || (dcs_id in rec.user_aliases) || (dc_id in rec.defined) ||
		           (attr_id in rec.user_aliases) || (attrs_id in rec.user_aliases) || (attrs_id in rec.rename)
		if uses_dc {
			mo.opaque = true
			st.changed = true
		}
	}
}

pr_mark_enum_mods_opaque :: proc(st: ^Prune_State) {
	if st.enum_mods_opaque {
		return
	}
	if st.log != nil {
		st.log.enum_mods_opaque = true
		return
	}
	st.enum_mods_opaque = true
	conv_id := intern("_convert_")
	ge_id := intern("global_enum")
	for &mo in st.mod_objs {
		if mo.opaque || mo.mod_idx < 0 || mo.mod_idx >= len(ld_modules) {
			continue
		}
		rec := ld_modules[mo.mod_idx]
		is_user := !ld_in_lib(rec.path) && !strings.contains(rec.path, "site-packages")
		uses_en := is_user || (conv_id in rec.defined) || (ge_id in rec.rename) ||
		           rec.name_text == "socket" || rec.name_text == "signal" || rec.name_text == "http" || rec.name_text == "re"
		if uses_en {
			mo.opaque = true
			st.changed = true
		}
	}
}

// Records dynamic reflection (`getattr`/`dir`/`vars`/`__dict__`) on a module object expression.
pr_note_mod_reflection :: proc(st: ^Prune_State, obj: u32, pos: u32) {
	if obj == 0 {
		pr_mark_all_mods_opaque(st)
		return
	}
	mi, target := pr_resolve_mod_idx(st, obj, pos)
	switch target {
	case .Native_Mod:
		// Native modules do not have `__canopy_getmod_N` export tables.
		return
	case .Py_Mod:
		// Inside CPython Lib's `typing.py`:
		// - `_GenericAlias.__reduce__` (`globals()[self._name]`) only looks up generic alias names;
		// - `typing.__getattr__` (`getattr(re, attr)`) only looks up `Pattern`/`Match` on `re`.
		if source_is_combined && ld_in_lib(path_at(pos)) && strings.has_suffix(path_at(pos), "typing.py") {
			if mi >= 0 && mi < len(ld_modules) && (ld_modules[mi].name_text == "typing" || ld_modules[mi].name_text == "re") {
				return
			}
		}
		pr_mark_mod_opaque(st, mi)
		return
	case .Unknown:
	}
	if source_is_combined {
		p := path_at(pos)
		if ld_in_lib(p) {
			if strings.has_suffix(p, "dataclasses.py") {
				pr_mark_dataclass_mods_opaque(st)
				return
			}
			if strings.has_suffix(p, "enum.py") {
				pr_mark_enum_mods_opaque(st)
				return
			}
			if strings.has_suffix(p, "_py_warnings.py") {
				pr_mark_warning_exports(st)
				return
			}
			if strings.has_suffix(p, "encodings/__init__.py") || strings.has_suffix(p, "encodings\\__init__.py") {
				pr_mark_mod_prefix_opaque(st, "encodings.")
				return
			}
		} else if strings.contains(p, "site-packages") {
			if strings.has_suffix(p, "textual/widgets/__init__.py") || strings.has_suffix(p, "textual\\widgets\\__init__.py") {
				pr_mark_mod_prefix_opaque(st, "textual.widgets.")
				return
			}
			if strings.has_suffix(p, "rich/_unicode_data/__init__.py") || strings.has_suffix(p, "rich\\_unicode_data\\__init__.py") {
				pr_mark_mod_prefix_opaque(st, "rich._unicode_data.")
				return
			}
			if strings.has_suffix(p, "pygments/lexers/__init__.py") || strings.has_suffix(p, "pygments\\lexers\\__init__.py") {
				pr_mark_mod_prefix_opaque(st, "pygments.lexers.")
				return
			}
			if strings.has_suffix(p, "pygments/styles/__init__.py") || strings.has_suffix(p, "pygments\\styles\\__init__.py") {
				pr_mark_mod_prefix_opaque(st, "pygments.styles.")
				return
			}
			if strings.has_suffix(p, "attr/_make.py") || strings.has_suffix(p, "attr\\_make.py") {
				pr_mark_dataclass_mods_opaque(st)
				return
			}
		}
	}
	pr_mark_all_mods_opaque(st)
}

pr_mark_io_stream_attrs :: proc(st: ^Prune_State) {
	if st.io_wrappers_marked {
		return
	}
	if st.log != nil {
		st.log.io_wrappers = true
		return
	}
	st.io_wrappers_marked = true
	io_methods := [?]string {
		"read", "read1", "readable", "readall", "readinto", "readline",
		"write", "writable", "seek", "seekable", "tell", "truncate",
		"flush", "close", "closed", "fileno", "isatty",
		"decode", "reset", "getstate", "setstate",
	}
	for m in io_methods {
		if id, ok := intern_map[m]; ok {
			pr_mark_global_attr(st, id)
		}
	}
}

pr_check_native_wrapper_name :: proc(st: ^Prune_State, name: u32) {
	text := pr_display_text(name)
	switch text {
	case "BufferedReader", "BufferedWriter", "BufferedRandom", "BufferedRWPair", "TextIOWrapper", "IncrementalNewlineDecoder":
		pr_mark_io_stream_attrs(st)
	case "insort", "insort_left", "insort_right":
		pr_mark_global_attr(st, st.insert_id)
	case "create_aggregate":
		for m in ([?]string{"step", "finalize"}) {
			if id, ok := intern_map[m]; ok {
				pr_mark_global_attr(st, id)
			}
		}
	case "create_window_function":
		for m in ([?]string{"step", "value", "inverse", "finalize"}) {
			if id, ok := intern_map[m]; ok {
				pr_mark_global_attr(st, id)
			}
		}
	case "select", "poll", "kqueue", "ioctl", "fcntl", "tcgetattr", "tcsetattr", "wrap_socket":
		if id, ok := intern_map["fileno"]; ok {
			pr_mark_global_attr(st, id)
		}
	case "fromfile", "tofile", "ParseFile", "dump", "load":
		for m in ([?]string{"read", "write"}) {
			if id, ok := intern_map[m]; ok {
				pr_mark_global_attr(st, id)
			}
		}
	}
}

pr_mark_inst :: proc(st: ^Prune_State, ii: int) {
	if ii < 0 || ii >= len(ck_insts) || !st.inst_orig_used[ii] {
		return
	}
	if !st.inst_live[ii] {
		if st.log != nil {
			append(&st.log.insts, ii)
			return
		}
		st.inst_live[ii] = true
		st.changed = true
	}
}

pr_mark_tmpl_dyn :: proc(st: ^Prune_State, ti: int, as_value := true) {
	if ti < 0 || ti >= len(ck_tmpls) {
		return
	}
	di := ck_tmpls[ti].dyn_inst
	if di >= 0 {
		if as_value && pr_is_lib_inspect_getmembers(di) {
			pr_mark_computed_read_refl(st)
			pr_mark_all_mods_opaque(st)
		}
		if as_value && (pr_is_lib_check_methods(di) || pr_is_lib_runtime_checkable(di)) {
			pr_mark_computed_read_refl(st)
		}
		if as_value && pr_is_lib_functools_wraps(di) {
			pr_mark_computed_read_refl(st)
		}
		if as_value && pr_is_lib_functools_update_wrapper(di) && !st.in_functools_wraps {
			pr_mark_computed_read_refl(st)
		}
		if as_value && pr_is_lib_get_annotations(di) {
			pr_mark_get_ann_eval_str(st)
		}
		pr_mark_inst(st, di)
	}
}

pr_mark_meth_live :: proc(st: ^Prune_State, mi: u32) {
	if mi == 0 || int(mi) >= len(cmethods) {
		return
	}
	if !st.meth_live[mi] {
		if st.log != nil {
			append(&st.log.meth_live, mi)
			return
		}
		st.meth_live[mi] = true
		st.changed = true
	}
}

pr_mark_meth_slot :: proc(st: ^Prune_State, mi: u32) {
	if mi == 0 || int(mi) >= len(cmethods) {
		return
	}
	if st.log != nil {
		if !st.meth_slot[mi] {
			append(&st.log.meth_slot, mi)
		}
		return
	}
	pr_mark_meth_live(st, mi)
	if !st.meth_slot[mi] {
		st.meth_slot[mi] = true
		st.changed = true
	}
}

pr_mark_cls_live :: proc(st: ^Prune_State, cid: int) {
	if cid < 0 || cid >= len(classes) {
		return
	}
	if !st.cls_live[cid] {
		if st.log != nil {
			append(&st.log.cls_live, cid)
			return
		}
		st.cls_live[cid] = true
		st.changed = true
		if classes[cid].dyn {
			pr_mark_cls_escapes(st, cid)
		}
		for b in classes[cid].bases {
			if b.cid >= 0 {
				pr_mark_cls_live(st, b.cid)
			}
		}
	}
}

pr_mark_cls_escapes :: proc(st: ^Prune_State, cid: int) {
	if cid < 0 || cid >= len(classes) {
		return
	}
	if st.log != nil {
		if !st.cls_escapes[cid] {
			append(&st.log.cls_escapes, cid)
		}
		return
	}
	pr_mark_cls_live(st, cid)
	if !st.cls_escapes[cid] {
		st.cls_escapes[cid] = true
		st.changed = true
		for b in classes[cid].bases {
			if b.cid >= 0 {
				pr_mark_cls_escapes(st, b.cid)
			}
		}
	}
}

pr_mark_cls_all_slots :: proc(st: ^Prune_State, cid: int) {
	if cid < 0 || cid >= len(classes) {
		return
	}
	if st.log != nil {
		if !st.cls_all_slots[cid] {
			append(&st.log.cls_all_slots, cid)
		}
		return
	}
	pr_mark_cls_escapes(st, cid)
	if !st.cls_all_slots[cid] {
		st.cls_all_slots[cid] = true
		st.changed = true
		for b in classes[cid].bases {
			if b.cid >= 0 {
				pr_mark_cls_all_slots(st, b.cid)
			}
		}
	}
}

pr_mark_cls_attr :: proc(st: ^Prune_State, cid: int, attr: u32) {
	if cid < 0 || cid >= len(classes) || attr == 0 {
		return
	}
	key := ck_ckey(cid, attr)
	if st.log != nil {
		if !st.cls_dyn_attrs[key] {
			append(&st.log.cls_attrs, Prune_Cls_Attr{cid = cid, attr = attr})
		}
		return
	}
	pr_mark_cls_live(st, cid)
	if !st.cls_dyn_attrs[key] {
		st.cls_dyn_attrs[key] = true
		st.changed = true
		for b in classes[cid].bases {
			if b.cid >= 0 {
				pr_mark_cls_attr(st, b.cid, attr)
			}
		}
	}
}

pr_mark_global_attr :: proc(st: ^Prune_State, attr: u32) {
	if attr == 0 {
		return
	}
	if !st.global_dyn_attrs[attr] {
		if st.log != nil {
			append(&st.log.global_attrs, attr)
			return
		}
		st.global_dyn_attrs[attr] = true
		st.changed = true
	}
}

pr_mark_computed_read_refl :: proc(st: ^Prune_State) {
	if !st.computed_read_refl {
		if st.log != nil {
			st.log.computed_read_refl = true
			return
		}
		st.computed_read_refl = true
		st.changed = true
	}
}

pr_mark_computed_set_refl :: proc(st: ^Prune_State) {
	if !st.computed_set_refl {
		if st.log != nil {
			st.log.computed_set_refl = true
			return
		}
		st.computed_set_refl = true
		st.changed = true
	}
}

pr_mark_global_prefix :: proc(st: ^Prune_State, pfx: string) {
	if pfx == "" {
		return
	}
	if !st.global_attr_prefixes[pfx] {
		if st.log != nil {
			append(&st.log.global_prefixes, pfx)
			return
		}
		st.global_attr_prefixes[pfx] = true
		st.changed = true
	}
}

pr_matches_global_prefix :: proc(st: ^Prune_State, attr: u32) -> bool {
	if len(st.global_attr_prefixes) == 0 {
		return false
	}
	text := intern_get(attr)
	for pfx in st.global_attr_prefixes {
		if strings.has_prefix(text, pfx) {
			return true
		}
	}
	return false
}

pr_mark_rt_cls_attr_read :: proc(st: ^Prune_State, rc_idx: int) {
	if rc_idx < 0 || rc_idx >= len(st.rt_classes) {
		return
	}
	if !st.rt_classes[rc_idx].has_cls_attr_read {
		if st.log != nil {
			append(&st.log.rt_cls_attr_read, rc_idx)
			return
		}
		st.rt_classes[rc_idx].has_cls_attr_read = true
		st.changed = true
	}
}

// Marks runtime class `rc_idx` and its entire inheritance hierarchy (ancestors + descendants,
// plus any runtime class with an unresolved dynamic base) as reflective/opaque, without poisoning
// unrelated classes across the program.
pr_mark_rt_hierarchy_opaque :: proc(st: ^Prune_State, rc_idx: int) {
	if rc_idx < 0 || rc_idx >= len(st.rt_classes) {
		return
	}
	if st.log != nil {
		if !st.rt_hier_marked[rc_idx] {
			append(&st.log.rt_hier_opaque, rc_idx)
		}
		return
	}
	if st.rt_hier_marked[rc_idx] {
		return
	}
	st.rt_hier_marked[rc_idx] = true
	pr_mark_rt_opaque(st, rc_idx)
	pr_mark_rt_used(st, rc_idx)
	for b in st.rt_classes[rc_idx].base_rts {
		pr_mark_rt_hierarchy_opaque(st, b)
	}
	for s in st.rt_classes[rc_idx].sub_rts {
		pr_mark_rt_hierarchy_opaque(st, s)
	}
	for i in 0 ..< len(st.rt_classes) {
		if st.rt_classes[i].has_unknown_base {
			pr_mark_rt_opaque(st, i)
			pr_mark_rt_used(st, i)
		}
	}
}

pr_mark_static_hierarchy_slots :: proc(st: ^Prune_State, cid: int) {
	if cid < 0 || cid >= len(classes) {
		return
	}
	if st.log != nil {
		if !st.cls_all_slots[cid] {
			append(&st.log.static_hier_slots, cid)
		}
		return
	}
	if st.cls_all_slots[cid] {
		return
	}
	pr_mark_cls_all_slots(st, cid)
	if cid < len(st.static_sub_cids) {
		for sub in st.static_sub_cids[cid] {
			pr_mark_static_hierarchy_slots(st, sub)
		}
	}
}

pr_mark_deferred_sym :: proc(st: ^Prune_State, sym: u32) {
	if !st.deferred_sym_live[sym] {
		if st.log != nil {
			append(&st.log.deferred_syms, sym)
			return
		}
		st.deferred_sym_live[sym] = true
		st.changed = true
	}
}

pr_mark_rt_protocol_attrs :: proc(st: ^Prune_State, rc_idx: int) {
	if rc_idx < 0 || rc_idx >= len(st.rt_classes) {
		return
	}
	pr_mark_rt_hierarchy_opaque(st, rc_idx)
	rc := &st.rt_classes[rc_idx]
	for m in rc.methods {
		pr_mark_global_attr(st, m.key_name)
	}
	if rc.ns_param != 0 {
		fn := nodes[ck_insts[rc.cbody_inst].node]
		for s in list_get(fn.c) {
			if kname, _, ok := pr_is_ns_store(s, rc.ns_param); ok && !pr_is_meta_key(kname) {
				pr_mark_global_attr(st, kname)
			}
		}
	}
	for b in rc.base_rts {
		pr_mark_rt_protocol_attrs(st, b)
	}
}

pr_scope_runtime_checkable_arg :: proc(st: ^Prune_State, arg: u32, pos: u32) -> bool {
	if arg == 0 {
		return false
	}
	an := nodes[arg]
	if an.kind == .Name && an.b != 0 {
		if rc_idx, ok := st.rt_by_sym[an.b]; ok {
			pr_mark_rt_protocol_attrs(st, rc_idx)
			return true
		}
		if rc_idx, ok := st.rt_by_hidden[an.b]; ok {
			pr_mark_rt_protocol_attrs(st, rc_idx)
			return true
		}
	} else if an.kind == .Call && nodes[an.a].kind == .Subscript &&
	          nodes[nodes[an.a].a].kind == .Name && nodes[nodes[an.a].a].b != 0 {
		if rc_idx, ok := st.rt_by_prep_sym[nodes[nodes[an.a].a].b]; ok {
			pr_mark_rt_protocol_attrs(st, rc_idx)
			return true
		}
	}
	return pr_scope_reflect_receiver(st, arg, pos)
}

// Resolves whether expression `obj` is a receiver whose reflection can be soundly scoped
// (returns true if handled without falling back to global `all_reflection`).
pr_scope_reflect_receiver :: proc(st: ^Prune_State, obj: u32, pos: u32) -> bool {
	if obj != 0 && nodes[obj].kind == .Name && nodes[obj].b != 0 && st.native_opaque_syms[nodes[obj].b] {
		// Native CFFI extension / lib / ffi object: reflection cannot reach Python classes or modules.
		return true
	}
	// Freshly constructed empty `types.ModuleType(name)` (e.g. `types.ModuleType('x').__dict__`):
	// its empty namespace cannot reflect on any existing class or module.
	if obj != 0 && nodes[obj].kind == .Call {
		cn := nodes[nodes[obj].a]
		if (cn.kind == .Attribute && intern_get(cn.b) == "ModuleType") ||
		   (cn.kind == .Name && pr_display_text(cn.a) == "ModuleType") {
			return true
		}
	}
	// Inside CPython Lib's `inspect.getmembers`/`_getmembers`, reflection on `object`/`base`
	// is scoped at each `getmembers(obj, ...)` call site.
	if st.in_inspect_getmembers && nodes[obj].kind == .Name && (intern_get(nodes[obj].a) == "object" || intern_get(nodes[obj].a) == "base") {
		return true
	}
	if pr_is_module_obj_expr(st, obj) {
		pr_note_mod_reflection(st, obj, pos)
		return true
	}
	// Inside CPython Lib's `typing.runtime_checkable(cls)`, `getattr(cls, attr, None)` only
	// inspects the argument `cls`, which is already marked at each `runtime_checkable(C)` call site.
	if st.in_runtime_checkable && st.cur_self_name != 0 && nodes[obj].kind == .Name && nodes[obj].a == st.cur_self_name {
		return true
	}
	// Inside CPython Lib's `os._wrap_close.__getattr__`, `self._stream` is always a subprocess pipe stream.
	if source_is_combined && ld_in_lib(path_at(pos)) && strings.has_suffix(path_at(pos), "os.py") &&
	   nodes[obj].kind == .Attribute && intern_get(nodes[obj].b) == "_stream" {
		pr_mark_io_stream_attrs(st)
		return true
	}
	// Inside CPython Lib's `codecs.py`, `StreamReader`/`StreamWriter.__getattr__` delegates to `self.stream`.
	if source_is_combined && ld_in_lib(path_at(pos)) && strings.has_suffix(path_at(pos), "codecs.py") &&
	   nodes[obj].kind == .Attribute && intern_get(nodes[obj].b) == "stream" {
		pr_mark_io_stream_attrs(st)
		return true
	}
	// Inside CPython Lib's `enum.py`, reflection in `EnumType`/`property` only inspects Enum classes
	// (which already have `is_custom_meta = true` and `opaque = true` via `metaclass=EnumType`).
	if source_is_combined && ld_in_lib(path_at(pos)) && strings.has_suffix(path_at(pos), "enum.py") {
		return true
	}
	// Inside CPython Lib's `dataclasses.py`, reflection operates exclusively on `@dataclass`
	// classes and their subclasses (which all have `opaque = true`).
	if source_is_combined && ld_in_lib(path_at(pos)) && strings.has_suffix(path_at(pos), "dataclasses.py") {
		return true
	}
	// Inside `site-packages/rich/repr.py`, `auto_rich_repr` runs only on `@rich.repr.auto`
	// classes whose `__init__` parameter names are already marked (or opaque if inherited).
	if source_is_combined && strings.contains(path_at(pos), "site-packages") &&
	   (strings.has_suffix(path_at(pos), "rich/repr.py") || strings.has_suffix(path_at(pos), "rich\\repr.py")) {
		return true
	}
	// Inside CPython Lib's `functools.update_wrapper` (when called via default args / `functools.wraps`),
	// `getattr(wrapped, attr)` only copies dunders (`WRAPPER_ASSIGNMENTS`) and function `__dict__`.
	if st.in_functools_upd_wrap {
		pr_mark_global_attr(st, st.update_id)
		return true
	}
	// Inside CPython Lib's `functools.py`: `_singledispatchmethod_get.__getattr__` only permits 5 dunders,
	// and `cached_property.__get__` only accesses `instance.__dict__` (instance cache, never class methods).
	if source_is_combined && ld_in_lib(path_at(pos)) && strings.has_suffix(path_at(pos), "functools.py") {
		if nodes[obj].kind == .Attribute && intern_get(nodes[obj].b) == "func" {
			return true
		}
		if nodes[obj].kind == .Name && intern_get(nodes[obj].a) == "instance" {
			return true
		}
	}
	// Inside CPython Lib's `ast.py`, `iter_fields(node)` only inspects `ast.AST` nodes (`_fields`),
	// never unrelated runtime/static classes.
	if source_is_combined && ld_in_lib(path_at(pos)) && strings.has_suffix(path_at(pos), "ast.py") &&
	   nodes[obj].kind == .Name && intern_get(nodes[obj].a) == "node" {
		return true
	}
	// Inside CPython Lib's `typing.py`:
	//  - `_BaseGenericAlias.__getattr__`/`__dir__` purely forward to `self.__origin__` (cannot invent new attr names);
	//  - `_proto_hook` checks `attr in base.__dict__` only for `cls.__protocol_attrs__` of `@runtime_checkable`
	//    Protocol classes, whose method/attribute names are already marked in `global_dyn_attrs` by `pr_mark_rt_protocol_attrs`.
	if source_is_combined && ld_in_lib(path_at(pos)) && strings.has_suffix(path_at(pos), "typing.py") {
		if nodes[obj].kind == .Attribute && intern_get(nodes[obj].b) == "__origin__" {
			return true
		}
		if nodes[obj].kind == .Name && intern_get(nodes[obj].a) == "base" {
			return true
		}
	}
	// Inside CPython Lib's `importlib/_bootstrap.py`:
	// `FrozenImporter._fix_up_module` asserts `sorted(vars(state)) == ['filename', 'origname']`
	// on `spec.loader_state` (a `SimpleNamespace`, never a user class or module).
	// `_wrap(new, old)` is CPython's bootstrap substitute for `functools.update_wrapper` on functions.
	if source_is_combined && ld_in_lib(path_at(pos)) &&
	   (strings.has_suffix(path_at(pos), "importlib/_bootstrap.py") || strings.has_suffix(path_at(pos), "importlib\\_bootstrap.py")) {
		if nodes[obj].kind == .Name && (intern_get(nodes[obj].a) == "state" || intern_get(nodes[obj].a) == "old") {
			return true
		}
	}
	// Inside CPython Lib's `importlib/_bootstrap_external.py`:
	// `SourceLoader.exec_module(self, module)` executes newly loaded module code in `module.__dict__`
	// (a freshly constructed module namespace, never reflecting on unrelated compiled classes/modules).
	// `_wrap(new, old)` is CPython's bootstrap substitute for `functools.update_wrapper` on functions.
	if source_is_combined && ld_in_lib(path_at(pos)) &&
	   (strings.has_suffix(path_at(pos), "importlib/_bootstrap_external.py") || strings.has_suffix(path_at(pos), "importlib\\_bootstrap_external.py")) {
		if nodes[obj].kind == .Name && (intern_get(nodes[obj].a) == "module" || intern_get(nodes[obj].a) == "old") {
			return true
		}
	}
	if cid, ok := pr_node_static_cls_cid(obj); ok {
		pr_mark_cls_all_slots(st, cid)
		return true
	}
	on := nodes[obj]
	if on.kind == .Name && on.b != 0 {
		if rc_idx, ok := st.rt_by_sym[on.b]; ok {
			pr_mark_rt_hierarchy_opaque(st, rc_idx)
			return true
		}
		if rc_idx, ok := st.rt_by_hidden[on.b]; ok {
			pr_mark_rt_hierarchy_opaque(st, rc_idx)
			return true
		}
	} else if on.kind == .Call && nodes[on.a].kind == .Name && nodes[on.a].b != 0 {
		// Direct constructor call `Cls(...)` (e.g. `vars(OrderedDict())`) only reflects on `Cls`'s hierarchy.
		if rc_idx, ok := st.rt_by_sym[nodes[on.a].b]; ok {
			pr_mark_rt_hierarchy_opaque(st, rc_idx)
			return true
		}
		if rc_idx, ok := st.rt_by_hidden[nodes[on.a].b]; ok {
			pr_mark_rt_hierarchy_opaque(st, rc_idx)
			return true
		}
		if symbols[nodes[on.a].b].kind == .Class {
			cid := int(nodes[symbols[nodes[on.a].b].node].c)
			pr_mark_cls_all_slots(st, cid)
			return true
		}
	} else if on.kind == .Call && nodes[on.a].kind == .Subscript &&
	          nodes[nodes[on.a].a].kind == .Name && nodes[nodes[on.a].a].b != 0 {
		if rc_idx, ok := st.rt_by_prep_sym[nodes[nodes[on.a].a].b]; ok {
			pr_mark_rt_hierarchy_opaque(st, rc_idx)
			return true
		}
	}
	if on.kind == .Name && on.b != 0 {
		if st.mro_loop_name != 0 && on.a == st.mro_loop_name && st.mro_loop_rc >= 0 {
			pr_mark_rt_hierarchy_opaque(st, st.mro_loop_rc)
			return true
		}
		if st.cur_rt_cls >= 0 && ((st.cur_self_name != 0 && on.a == st.cur_self_name) || pr_self_inst_var_has(st, on.a)) {
			// For user-code classes where `K.m` was read directly on the class symbol, an unbound
			// call `K.m(other_obj)` could pass an unrelated receiver; stay conservative there.
			is_lib_or_tp := source_is_combined && (ld_in_lib(path_at(pos)) || strings.contains(path_at(pos), "site-packages"))
			if is_lib_or_tp || !st.rt_classes[st.cur_rt_cls].has_cls_attr_read {
				pr_mark_rt_hierarchy_opaque(st, st.cur_rt_cls)
				return true
			}
		}
		if st.cur_static_cid >= 0 && st.cur_self_name != 0 && on.a == st.cur_self_name {
			is_lib_or_tp := source_is_combined && (ld_in_lib(path_at(pos)) || strings.contains(path_at(pos), "site-packages"))
			if is_lib_or_tp {
				pr_mark_static_hierarchy_slots(st, st.cur_static_cid)
				return true
			}
		}
	}
	return false
}

pr_mark_all_reflection :: proc(st: ^Prune_State) {
	if !st.all_reflection {
		if st.log != nil {
			st.log.all_reflection = true
			return
		}
		st.all_reflection = true
		st.changed = true
	}
}

pr_mark_custom_metaclass :: proc(st: ^Prune_State) {
	if !st.has_custom_metaclass {
		if st.log != nil {
			st.log.has_custom_metaclass = true
			return
		}
		st.has_custom_metaclass = true
		st.changed = true
	}
}

pr_mark_rt_used :: proc(st: ^Prune_State, rc_idx: int) {
	if rc_idx < 0 || rc_idx >= len(st.rt_classes) {
		return
	}
	if !st.rt_classes[rc_idx].used {
		if st.log != nil {
			append(&st.log.rt_used, rc_idx)
			return
		}
		st.rt_classes[rc_idx].used = true
		st.changed = true
	}
}

pr_mark_rt_opaque :: proc(st: ^Prune_State, rc_idx: int) {
	if rc_idx < 0 || rc_idx >= len(st.rt_classes) {
		return
	}
	if !st.rt_classes[rc_idx].opaque {
		if st.log != nil {
			append(&st.log.rt_opaque, rc_idx)
			return
		}
		st.rt_classes[rc_idx].opaque = true
		st.changed = true
	}
}

pr_mark_user_init_subclass :: proc(st: ^Prune_State) {
	if !st.has_user_init_subclass {
		if st.log != nil {
			st.log.has_user_init_subclass = true
			return
		}
		st.has_user_init_subclass = true
		st.changed = true
	}
}

pr_check_escape_type :: proc(st: ^Prune_State, t: Type_Id, allow_non_escaping: bool) {
	if allow_non_escaping || !pr_type_is_cls_or_inst(t) {
		return
	}
	pr_mark_cls_escapes(st, int(types[t].a))
}

pr_scan_params_defaults :: proc(st: ^Prune_State, params_ref: u32) {
	params := list_get(params_ref)
	for k := 0; k + 2 < len(params); k += 3 {
		_, dflt := param_split(params[k + 1])
		if dflt != 0 {
			pr_scan_expr(st, dflt, false)
		}
	}
}

pr_scan_stmts :: proc(st: ^Prune_State, ref: u32) {
	saved_seq_sym, saved_seq_items := st.seq_str_list_sym, st.seq_str_list_items
	st.seq_str_list_sym, st.seq_str_list_items = 0, 0
	for s in list_get(ref) {
		pr_scan_stmt(st, s)
		nd := nodes[s]
		if nd.kind == .Pass {
			continue
		}
		st.seq_str_list_sym, st.seq_str_list_items = 0, 0
		if nd.kind == .Assign && nd.c == 0 && nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 {
			rhs := nodes[nd.b]
			allow_seq := rhs.kind == .Tuple_Display ||
				((rhs.kind == .List_Display || rhs.kind == .Set_Display) &&
				 source_is_combined && strings.contains(path_at(nd.pos), "site-packages") &&
				 strings.has_suffix(path_at(nd.pos), "typing_extensions.py"))
			if allow_seq {
				items := list_get(rhs.a)
				all_str := len(items) > 0
				for it in items {
					if nodes[it].kind != .Str_Lit {
						all_str = false
						break
					}
				}
				if all_str {
					st.seq_str_list_sym = nodes[nd.a].b
					st.seq_str_list_items = rhs.a
				}
			}
		}
	}
	st.seq_str_list_sym, st.seq_str_list_items = saved_seq_sym, saved_seq_items
}

pr_scan_target :: proc(st: ^Prune_State, target: u32) {
	if target == 0 {
		return
	}
	tn := nodes[target]
	#partial switch tn.kind {
	case .Name:
		// Target write: does not count as a read of a runtime class symbol or escaping function value.
		return
	case .Subscript:
		if tn.c == GLOBALS_ACCESS {
			if tn.e == 0 {
				pr_mark_live_globals_all(st)
			}
			pr_scan_expr(st, tn.b, false)
			return
		}
		// `obj.__dict__["const"] = val` only accesses attribute `"const"`.
		if nodes[tn.a].kind == .Attribute && nodes[tn.a].b == st.dict_id && nodes[tn.b].kind == .Str_Lit {
			if cid, ok := pr_node_static_cls_cid(nodes[tn.a].a); ok {
				pr_mark_cls_attr(st, cid, nodes[tn.b].a)
			} else if !pr_is_module_obj_expr(st, nodes[tn.a].a) && pr_may_be_user_obj(nodes[nodes[tn.a].a].type) {
				pr_mark_global_attr(st, nodes[tn.b].a)
			}
			pr_scan_expr(st, nodes[tn.a].a, false)
		} else if nodes[tn.a].kind == .Attribute && nodes[tn.a].b == st.dict_id && pr_is_module_obj_expr(st, nodes[tn.a].a) {
			// Writing `globals()[k] = val` / `mod.__dict__[k] = val` does not read exports from `mod`.
			pr_scan_expr(st, nodes[tn.a].a, false)
			pr_scan_expr(st, tn.b, false)
		} else {
			pr_scan_expr(st, tn.a, false)
			pr_scan_expr(st, tn.b, false)
		}
	case .Attribute:
		switch tn.d {
		case ATTR_FIELD:
			if cid, ok := pr_node_inst_cid(tn.a); ok {
				pr_mark_cls_live(st, cid)
			}
			pr_scan_expr(st, tn.a, true)
		case ATTR_CLASS_ATTR:
			pr_mark_cls_live(st, int(tn.c))
			pr_scan_expr(st, tn.a, true)
		case ATTR_CLASS_SLOT:
			pr_mark_cls_live(st, int(tn.c))
			pr_mark_meth_slot(st, tn.e)
			pr_scan_expr(st, tn.a, true)
		case ATTR_DYNAMIC:
			if cid, ok := pr_node_static_cls_cid(tn.a); ok {
				pr_mark_cls_attr(st, cid, tn.b)
			} else if pr_may_be_user_obj(nodes[tn.a].type) {
				pr_mark_global_attr(st, tn.b)
			}
			pr_scan_expr(st, tn.a, false)
		case:
			pr_scan_expr(st, tn.a, false)
		}
	case .Tuple_Display, .List_Display:
		for item in list_get(tn.a) {
			pr_scan_target(st, item)
		}
	case .Starred:
		pr_scan_target(st, tn.a)
	case:
		pr_scan_expr(st, target, false)
	}
}

pr_scan_stmt :: proc(st: ^Prune_State, s: u32) {
	if s == 0 {
		return
	}
	if rc_idx, is_rt_def := st.rt_deferred_stmt[s]; is_rt_def && !st.rt_classes[rc_idx].used {
		return
	}
	if gsym, is_cl_def := st.deferred_closure_stmt[s]; is_cl_def && !st.deferred_sym_live[gsym] {
		return
	}
	if target_mi, is_imp := st.deferred_import_stmt[s]; is_imp && !st.mod_init_demanded[target_mi] {
		return
	}
	nd := nodes[s]
	#partial switch nd.kind {
	case .Pass, .Break, .Continue, .Import, .Import_From:
		return
	case .Func_Def:
		// Top-level Func_Def (including non-glob slots): scanned only when read or exposed via globals().
		return
	case .Class_Def:
		// Static Class_Def: methods are scanned only when live.
	case .Expr_Stmt:
		pr_scan_expr(st, nd.a, true)
	case .Assign:
		// Skip treating `K = __canopy_clsN_K` as a read that forces runtime class K used.
		if _, is_alias := st.rt_alias_stmt[s]; is_alias {
			return
		}
		// Write-only `d = mod.__dict__`: keep `mod` alive without marking `mod` opaque or escaped.
		if st.write_only_mod_dict[s] {
			pr_scan_expr(st, nodes[nd.b].a, true)
			return
		}
		// Aliasing `typing.runtime_checkable` (e.g. `typing_extensions.runtime_checkable = typing.runtime_checkable`)
		// preserves call-site scoping without marking `runtime_checkable` as an unconstrained escaping value.
		if nd.c == 0 && nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 && st.rc_alias_syms[nodes[nd.a].b] &&
		   nodes[nd.b].kind == .Name && nodes[nd.b].b != 0 {
			if symbols[nodes[nd.b].b].kind == .Func {
				ti := emf_tmpl_of_sym(nodes[nd.b].b)
				if ti >= 0 && ck_tmpls[ti].dyn_inst >= 0 && pr_is_lib_runtime_checkable(ck_tmpls[ti].dyn_inst) {
					pr_mark_tmpl_dyn(st, ti, false)
					return
				}
			} else if st.rc_alias_syms[nodes[nd.b].b] {
				pr_mark_deferred_sym(st, nodes[nd.b].b)
				return
			}
		}
		// Aliasing `inspect.getmembers` preserves call-site scoping without treating it as escaping.
		if nd.c == 0 && nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 && st.gm_alias_syms[nodes[nd.a].b] &&
		   nodes[nd.b].kind == .Name && nodes[nd.b].b != 0 {
			if symbols[nodes[nd.b].b].kind == .Func {
				ti := emf_tmpl_of_sym(nodes[nd.b].b)
				if ti >= 0 && ck_tmpls[ti].dyn_inst >= 0 && pr_is_lib_inspect_getmembers(ck_tmpls[ti].dyn_inst) {
					pr_mark_tmpl_dyn(st, ti, false)
					return
				}
			} else if st.gm_alias_syms[nodes[nd.b].b] {
				pr_mark_deferred_sym(st, nodes[nd.b].b)
				return
			}
		}
		allow_rhs := nd.c == 0 && nodes[nd.a].kind == .Name && pr_type_is_cls_or_inst(nodes[nd.a].type) && nodes[nd.b].type == nodes[nd.a].type
		pr_scan_expr(st, nd.b, allow_rhs)
		pr_scan_target(st, nd.a)
		if nd.c == 0 && nodes[nd.a].kind == .Name {
			if pr_is_module_obj_expr(st, nd.b) {
				pr_mod_var_add(st, nodes[nd.a].a)
			} else {
				pr_mod_var_remove(st, nodes[nd.a].a)
			}
			if pr_is_self_cls_inst_expr(st, nd.b) {
				pr_self_inst_var_add(st, nodes[nd.a].a)
			} else {
				pr_self_inst_var_remove(st, nodes[nd.a].a)
			}
		}
		for t in list_get(nd.c) {
			pr_scan_target(st, t)
		}
	case .Ann_Assign:
		if nd.c != 0 {
			allow_rhs := nodes[nd.a].kind == .Name && pr_type_is_cls_or_inst(nodes[nd.a].type) && nodes[nd.c].type == nodes[nd.a].type
			pr_scan_expr(st, nd.c, allow_rhs)
			pr_scan_target(st, nd.a)
		}
	case .Aug_Assign:
		pr_scan_expr(st, nd.a, false)
		pr_scan_target(st, nd.a)
		pr_scan_expr(st, nd.b, false)
	case .Del:
		for t in list_get(nd.a) {
			tn := nodes[t]
			if tn.kind == .Attribute {
				switch tn.d {
				case ATTR_FIELD:
					if cid, ok := pr_node_inst_cid(tn.a); ok {
						pr_mark_cls_live(st, cid)
					}
					pr_scan_expr(st, tn.a, true)
				case ATTR_DYNAMIC:
					if cid, ok := pr_node_static_cls_cid(tn.a); ok {
						pr_mark_cls_attr(st, cid, tn.b)
					} else if pr_may_be_user_obj(nodes[tn.a].type) {
						pr_mark_global_attr(st, tn.b)
					}
					pr_scan_expr(st, tn.a, false)
				case:
					pr_scan_expr(st, t, false)
				}
			} else if tn.kind == .Subscript {
				pr_scan_expr(st, tn.a, false)
				pr_scan_expr(st, tn.b, false)
			} else {
				pr_scan_expr(st, t, false)
			}
		}
	case .If:
		pr_scan_expr(st, nd.a, pr_is_non_dyn_instance(nd.a))
		if mv, is_mt := pr_is_isinstance_module_type(nd.a); is_mt {
			saved_mv_n := st.mod_obj_var_n
			pr_mod_var_add(st, mv)
			pr_scan_stmts(st, nd.b)
			st.mod_obj_var_n = saved_mv_n
		} else {
			pr_scan_stmts(st, nd.b)
		}
		pr_scan_stmts(st, nd.c)
	case .While:
		pr_scan_expr(st, nd.a, pr_is_non_dyn_instance(nd.a))
		pr_scan_stmts(st, nd.b)
	case .For:
		pr_scan_expr(st, nd.b, false)
		pr_scan_target(st, nd.a)
		saved_mro_name, saved_mro_rc := st.mro_loop_name, st.mro_loop_rc
		saved_cl_name, saved_cl_items := st.const_loop_name, st.const_loop_items
		if nodes[nd.a].kind == .Name {
			if pr_is_self_mro_expr(st, nd.b) {
				st.mro_loop_name = nodes[nd.a].a
				st.mro_loop_rc = st.cur_rt_cls
			} else {
				itn := nodes[nd.b]
				if itn.kind == .Tuple_Display || itn.kind == .List_Display || itn.kind == .Set_Display {
					all_str := true
					items := list_get(itn.a)
					for item in items {
						if nodes[item].kind != .Str_Lit {
							all_str = false
							break
						}
					}
					if all_str && len(items) > 0 {
						st.const_loop_name = nodes[nd.a].a
						st.const_loop_items = itn.a
					}
				} else if itn.kind == .Name && itn.b != 0 {
					if items_ref, ok := st.const_str_lists[itn.b]; ok {
						st.const_loop_name = nodes[nd.a].a
						st.const_loop_items = items_ref
					} else if st.seq_str_list_sym != 0 && itn.b == st.seq_str_list_sym {
						st.const_loop_name = nodes[nd.a].a
						st.const_loop_items = st.seq_str_list_items
					}
				}
			}
		}
		pr_scan_stmts(st, nd.c)
		st.mro_loop_name, st.mro_loop_rc = saved_mro_name, saved_mro_rc
		st.const_loop_name, st.const_loop_items = saved_cl_name, saved_cl_items
	case .Return:
		if nd.a != 0 {
			allow_ret := pr_type_is_cls_or_inst(st.cur_ret_type) && nodes[nd.a].type == st.cur_ret_type
			pr_scan_expr(st, nd.a, allow_ret)
		}
	case .Assert, .Raise:
		pr_scan_expr(st, nd.a, false)
		pr_scan_expr(st, nd.b, false)
	case .Try:
		pr_scan_stmts(st, nd.a)
		for h in list_get(nd.b) {
			hn := nodes[h]
			pr_scan_expr(st, hn.a, false)
			pr_scan_stmts(st, hn.c)
		}
		pr_scan_stmts(st, nd.c)
		pr_scan_stmts(st, nd.d)
	}
}

pr_scan_call_args_typed :: proc(st: ^Prune_State, n: Node, ptypes: []u32, param_offset: int) {
	args := list_get(n.b)
	has_kw_or_star := n.c != 0 || .Bad_Arity in n.flags
	if !has_kw_or_star {
		for arg in args {
			if nodes[arg].kind == .Starred {
				has_kw_or_star = true
				break
			}
		}
	}
	for arg, k in args {
		allow := false
		pi := k + param_offset
		if !has_kw_or_star && pi < len(ptypes) {
			pt := Type_Id(ptypes[pi])
			if pr_type_is_cls_or_inst(pt) && nodes[arg].type == pt {
				allow = true
			}
		}
		pr_scan_expr(st, arg, allow)
	}
	kws := list_get(n.c)
	for i := 0; i + 1 < len(kws); i += 2 {
		if kws[i] == 0 {
			// `f(**m)` invokes m.keys() and m[k] in runtime/rt_sig.inc
			pr_mark_global_attr(st, st.keys_id)
		}
		pr_scan_expr(st, kws[i + 1], false)
	}
}

pr_check_metaclass_call :: proc(st: ^Prune_State, nd: Node) {
	args := list_get(nd.b)
	// Case 1: 3-arg type(name, bases, ns) call.
	if nd.builtin == .Type && len(args) == 3 {
		cls_name := intern_get(nodes[args[0]].a) if nodes[args[0]].kind == .Str_Lit else ""
		if nodes[args[1]].kind != .Tuple_Display {
			pr_mark_custom_metaclass(st)
		} else {
			for b in list_get(nodes[args[1]].a) {
				bn := nodes[b]
				is_meta_base := false
				if bn.kind == .Name && bn.b != 0 && symbols[bn.b].kind == .Builtin && symbols[bn.b].builtin == .Type {
					is_meta_base = true
				} else if bn.kind == .Name {
					bt := pr_display_text(bn.a)
					if bt == "ABCMeta" || bt == "_DeprecateByteStringMeta" {
						is_meta_base = true
					}
				}
				if is_meta_base && !pr_is_lib_meta_def(nd.pos, cls_name) {
					pr_mark_custom_metaclass(st)
				}
			}
		}
		return
	}
	// Case 2: Any call whose 3rd arg is a known cbody() call (class K(..., metaclass=M)).
	if len(args) == 3 && nodes[args[2]].kind == .Call {
		arg2 := nodes[args[2]]
		if arg2.builtin == .None && arg2.d == 0 && nodes[arg2.a].kind == .Name && nodes[arg2.a].b != 0 {
			ii := emf_inst_index(nodes[arg2.a].b)
			if rc_idx, is_cb := st.cbody_of_inst[ii]; is_cb {
				callee := nodes[nd.a]
				if !(callee.kind == .Name && pr_is_lib_known_meta_name(nd.pos, callee.a)) {
					pr_mark_custom_metaclass(st)
					pr_mark_rt_opaque(st, rc_idx)
					pr_mark_rt_used(st, rc_idx)
				}
			}
		}
	}
}

pr_scan_expr :: proc(st: ^Prune_State, e: u32, allow_non_escaping: bool) {
	if e == 0 {
		return
	}
	nd := nodes[e]
	pr_check_escape_type(st, nd.type, allow_non_escaping)

	#partial switch nd.kind {
	case .Int_Lit, .Float_Lit, .Str_Lit, .Bool_Lit, .None_Lit, .Ellipsis_Lit:
		return
	case .Name:
		pr_check_native_wrapper_name(st, nd.a)
		if nd.b != 0 {
			sym := symbols[nd.b]
			#partial switch sym.kind {
			case .Func:
				// Function used as a first-class value (direct call callees bypass pr_scan_expr).
				ti := emf_tmpl_of_sym(nd.b)
				pr_mark_tmpl_dyn(st, ti)
			case .Class:
				cid := int(nodes[sym.node].c)
				if allow_non_escaping {
					pr_mark_cls_live(st, cid)
				} else {
					pr_mark_cls_escapes(st, cid)
				}
			case .Global:
				if rc_idx, ok := st.rt_by_sym[nd.b]; ok {
					pr_mark_rt_used(st, rc_idx)
				}
				if rc_idx, ok := st.rt_by_hidden[nd.b]; ok {
					pr_mark_rt_used(st, rc_idx)
				}
				if tis, ok := st.slot_tmpls_of_sym[nd.b]; ok {
					for ti in tis {
						if st.log != nil {
							append(&st.log.slot_tmpls, ti)
						} else {
							pr_mark_tmpl_dyn(st, ti, true)
						}
					}
				}
				if _, ok := st.deferred_by_sym[nd.b]; ok {
					pr_mark_deferred_sym(st, nd.b)
				}
				if st.rc_alias_syms[nd.b] {
					pr_mark_computed_read_refl(st)
				}
				if st.gm_alias_syms[nd.b] {
					pr_mark_computed_read_refl(st)
					pr_mark_all_mods_opaque(st)
				}
			case .Builtin:
				if sym.builtin == .Eval || sym.builtin == .Exec {
					if !pr_is_safe_lib_eval_exec(nd.pos) {
						pr_mark_all_reflection(st)
						pr_mark_all_mods_opaque(st)
						pr_mark_live_globals_all(st)
					}
				} else if sym.builtin == .Getattr || sym.builtin == .Hasattr || sym.builtin == .Vars {
					if !(st.in_inspect_getmembers && sym.builtin == .Getattr) {
						pr_mark_computed_read_refl(st)
						pr_mark_all_mods_opaque(st)
					}
				} else if sym.builtin == .Setattr || sym.builtin == .Delattr {
					pr_mark_computed_set_refl(st)
				}
			}
		}
	case .Lambda:
		k := emf_inst_index(nd.c)
		if k >= 0 {
			pr_mark_tmpl_dyn(st, ck_insts[k].tmpl)
		}
	case .Unary, .Starred:
		pr_scan_expr(st, nd.a, false)
	case .Binary, .Bool_Op:
		// Inside a runtime class method, `self.__class__ == other.__class__ and <rhs>` proves
		// `other` is an instance of `self.__class__` within `<rhs>` (e.g. `self.__dict__ == other.__dict__`).
		if nd.kind == .Bool_Op && nd.op == .And && st.cur_rt_cls >= 0 && st.cur_self_name != 0 {
			lhs := nodes[nd.a]
			other_name: u32 = 0
			if lhs.kind == .Compare {
				cwords := list_get(lhs.b)
				if len(cwords) == 2 && (Op(cwords[0]) == .Eq || Op(cwords[0]) == .Is) {
					a_node := nodes[lhs.a]
					b_node := nodes[cwords[1]]
					if a_node.kind == .Attribute && intern_get(a_node.b) == "__class__" &&
					   b_node.kind == .Attribute && intern_get(b_node.b) == "__class__" &&
					   nodes[a_node.a].kind == .Name && nodes[b_node.a].kind == .Name {
						if nodes[a_node.a].a == st.cur_self_name {
							other_name = nodes[b_node.a].a
						} else if nodes[b_node.a].a == st.cur_self_name {
							other_name = nodes[a_node.a].a
						}
					}
				}
			}
			if other_name != 0 {
				pr_scan_expr(st, nd.a, false)
				saved_si := st.self_inst_var_n
				pr_self_inst_var_add(st, other_name)
				pr_scan_expr(st, nd.b, false)
				st.self_inst_var_n = saved_si
				return
			}
		}
		pr_scan_expr(st, nd.a, false)
		pr_scan_expr(st, nd.b, false)
	case .Subscript:
		// `globals()["name"]` marks only that specific symbol; `globals()[k]` marks all glob!=0 symbols.
		if nd.c == GLOBALS_ACCESS {
			if nd.e != 0 {
				gsym := symbols[nd.e]
				#partial switch gsym.kind {
				case .Func:
					pr_mark_tmpl_dyn(st, emf_tmpl_of_sym(nd.e), true)
				case .Class:
					pr_mark_cls_escapes(st, int(nodes[gsym.node].c))
				case .Global:
					if rc_idx, ok := st.rt_by_sym[nd.e]; ok {
						pr_mark_rt_used(st, rc_idx)
					}
					if rc_idx, ok := st.rt_by_hidden[nd.e]; ok {
						pr_mark_rt_used(st, rc_idx)
					}
					if tis, ok := st.slot_tmpls_of_sym[nd.e]; ok {
						for ti in tis {
							pr_mark_tmpl_dyn(st, ti, true)
						}
					}
					if _, ok := st.deferred_by_sym[nd.e]; ok {
						pr_mark_deferred_sym(st, nd.e)
					}
				}
			} else {
				pr_mark_live_globals_all(st)
			}
			pr_scan_expr(st, nd.b, false)
			return
		}
		// `sys.modules["name"]`: demand only that module instead of marking all module inits live.
		if pr_is_sys_modules_expr(nd.a) {
			if mname, ok := pr_resolve_const_mod_name(st, nd.b, nd.pos); ok {
				if mi, kind := pr_lookup_mod_by_name(st, mname); kind == .Py_Mod {
					if allow_non_escaping {
						pr_mark_mod_init_demanded(st, mi)
					} else {
						pr_mark_mod_escaped(st, mi)
					}
				}
				pr_scan_expr(st, nd.b, false)
				return
			}
		}
		// Exact sound pattern: `obj.__dict__["const"]` observes only `"const"`,
		// and `obj.__dict__[f"pfx_{...}"]` observes only prefix `"pfx_"`.
		if nodes[nd.a].kind == .Attribute && nodes[nd.a].b == st.dict_id {
			if nodes[nd.b].kind == .Str_Lit {
				if cid, ok := pr_node_static_cls_cid(nodes[nd.a].a); ok {
					pr_mark_cls_attr(st, cid, nodes[nd.b].a)
				} else if !pr_is_module_obj_expr(st, nodes[nd.a].a) && pr_may_be_user_obj(nodes[nodes[nd.a].a].type) {
					pr_mark_global_attr(st, nodes[nd.b].a)
				}
				pr_scan_expr(st, nodes[nd.a].a, false)
				return
			}
			if pfx := pr_expr_str_prefix(nd.b); pfx != "" {
				pr_mark_global_prefix(st, pfx)
				pr_scan_expr(st, nodes[nd.a].a, false)
				pr_scan_expr(st, nd.b, false)
				return
			}
		}
		pr_scan_expr(st, nd.a, false)
		pr_scan_expr(st, nd.b, false)
	case .Walrus:
		pr_scan_expr(st, nd.b, false)
	case .Super:
		if nd.c != 0 {
			pr_mark_cls_escapes(st, int(nd.c - 1))
		}
		pr_scan_expr(st, nd.a, false)
		pr_scan_expr(st, nd.b, false)
	case .If_Exp:
		pr_scan_expr(st, nd.a, pr_is_non_dyn_instance(nd.a))
		pr_scan_expr(st, nd.b, allow_non_escaping && nodes[nd.b].type == nd.type)
		pr_scan_expr(st, nd.c, allow_non_escaping && nodes[nd.c].type == nd.type)
	case .Slice:
		pr_scan_expr(st, nd.a, false)
		pr_scan_expr(st, nd.b, false)
		pr_scan_expr(st, nd.c, false)
	case .Compare:
		words := list_get(nd.b)
		// `"mod" in sys.modules` / `"mod" not in sys.modules` only observes that module's presence.
		if len(words) == 2 && (Op(words[0]) == .In || Op(words[0]) == .Not_In) && pr_is_sys_modules_expr(words[1]) {
			if mname, ok := pr_resolve_const_mod_name(st, nd.a, nd.pos); ok {
				if mi, kind := pr_lookup_mod_by_name(st, mname); kind == .Py_Mod {
					pr_mark_mod_init_demanded(st, mi)
				}
				pr_scan_expr(st, nd.a, false)
				return
			}
		}
		// Exact sound pattern: `'const_str' in obj.__dict__` / `'const_str' not in obj.__dict__`
		// observes only membership of `'const_str'` (used by random.Random.__init_subclass__).
		if len(words) == 2 && (Op(words[0]) == .In || Op(words[0]) == .Not_In) && nodes[nd.a].kind == .Str_Lit {
			rhs := nodes[words[1]]
			if rhs.kind == .Attribute && rhs.b == st.dict_id {
				pr_mark_global_attr(st, nodes[nd.a].a)
				pr_scan_expr(st, rhs.a, false)
				return
			}
		}
		// `a is b` / `a is not b` on static Instances compares pointers without boxing.
		_, lhs_inst := pr_node_inst_cid(nd.a)
		is_only := len(words) == 2 && (Op(words[0]) == .Is || Op(words[0]) == .Is_Not) &&
			lhs_inst && nodes[words[1]].type == nodes[nd.a].type
		pr_scan_expr(st, nd.a, is_only)
		for i := 1; i < len(words); i += 2 {
			pr_scan_expr(st, words[i], is_only)
		}
	case .List_Display, .Tuple_Display, .Set_Display:
		for item in list_get(nd.a) {
			pr_scan_expr(st, item, false)
		}
	case .Dict_Display:
		items := list_get(nd.a)
		for i := 0; i + 1 < len(items); i += 2 {
			if is_dict_unpack_key(items[i]) {
				// `{**m}` invokes m.keys() and m[k] in runtime/rt_sig.inc
				pr_mark_global_attr(st, st.keys_id)
			}
			pr_scan_expr(st, items[i], false)
			pr_scan_expr(st, items[i + 1], false)
		}
	case .List_Comp, .Gen_Exp:
		saved_cl_name, saved_cl_items := st.const_loop_name, st.const_loop_items
		for cl in list_get(nd.b) {
			cf := nodes[cl]
			// Exact sound pattern: `[... for x in dir(obj) if x.startswith("pfx")]`
			// observes only attribute names starting with the constant prefix(es).
			dir_filtered := false
			if nodes[cf.a].kind == .Name &&
			   nodes[cf.b].kind == .Call && nodes[cf.b].builtin == .Misc_Fn &&
			   nodes[nodes[cf.b].a].kind == .Name && intern_get(nodes[nodes[cf.b].a].a) == "dir" &&
			   len(list_get(nodes[cf.b].b)) == 1 {
				lvar_name := nodes[cf.a].a
				for cond in list_get(cf.c) {
					cn := nodes[cond]
					if cn.kind == .Call && nodes[cn.a].kind == .Attribute &&
					   nodes[nodes[cn.a].a].kind == .Name && nodes[nodes[cn.a].a].a == lvar_name &&
					   intern_get(nodes[cn.a].b) == "startswith" {
						sargs := list_get(cn.b)
						if len(sargs) >= 1 {
							sa := nodes[sargs[0]]
							if sa.kind == .Str_Lit && intern_get(sa.a) != "" {
								pr_mark_global_prefix(st, intern_get(sa.a))
								dir_filtered = true
							} else if sa.kind == .Tuple_Display {
								all_str := len(list_get(sa.a)) > 0
								for it in list_get(sa.a) {
									if nodes[it].kind != .Str_Lit || intern_get(nodes[it].a) == "" {
										all_str = false
										break
									}
								}
								if all_str {
									for it in list_get(sa.a) {
										pr_mark_global_prefix(st, intern_get(nodes[it].a))
									}
									dir_filtered = true
								}
							}
						}
					}
				}
			}
			pr_scan_target(st, cf.a)
			if dir_filtered {
				pr_scan_expr(st, list_get(nodes[cf.b].b)[0], false)
			} else {
				pr_scan_expr(st, cf.b, false)
			}
			if nodes[cf.a].kind == .Name {
				if st.const_loop_name == nodes[cf.a].a {
					st.const_loop_name, st.const_loop_items = 0, 0
				}
				itn := nodes[cf.b]
				if itn.kind == .Tuple_Display || itn.kind == .List_Display || itn.kind == .Set_Display {
					all_str := true
					items := list_get(itn.a)
					for item in items {
						if nodes[item].kind != .Str_Lit {
							all_str = false
							break
						}
					}
					if all_str && len(items) > 0 {
						st.const_loop_name = nodes[cf.a].a
						st.const_loop_items = itn.a
					}
				} else if itn.kind == .Name && itn.b != 0 {
					if items_ref, ok := st.const_str_lists[itn.b]; ok {
						st.const_loop_name = nodes[cf.a].a
						st.const_loop_items = items_ref
					} else if st.seq_str_list_sym != 0 && itn.b == st.seq_str_list_sym {
						st.const_loop_name = nodes[cf.a].a
						st.const_loop_items = st.seq_str_list_items
					}
				}
			}
			for cond in list_get(cf.c) {
				pr_scan_expr(st, cond, false)
			}
		}
		pr_scan_expr(st, nd.a, false)
		st.const_loop_name, st.const_loop_items = saved_cl_name, saved_cl_items
	case .Attribute:
		pr_check_native_wrapper_name(st, nd.b)
		if nd.b == st.doc_id && pr_can_be_dataclass_doc_target(st, nd.a, nd.pos) {
			pr_mark_doc_attr_read(st)
		}
		if nd.b == st.modules_id && pr_is_sys_expr(nd.a) {
			if !st.in_safe_sys_modules && !st.in_get_ann_no_eval {
				pr_mark_sys_modules_dyn(st)
			}
		}
		switch nd.d {
		case ATTR_NONE:
			// `type(x).__name__`
			pr_scan_expr(st, nd.a, false)
		case ATTR_FIELD:
			if cid, ok := pr_node_inst_cid(nd.a); ok {
				pr_mark_cls_live(st, cid)
			}
			pr_scan_expr(st, nd.a, true)
		case ATTR_CLASS_ATTR:
			pr_mark_cls_live(st, int(nd.c))
			pr_scan_expr(st, nd.a, true)
		case ATTR_CLASS_SLOT:
			pr_mark_cls_live(st, int(nd.c))
			pr_mark_meth_slot(st, nd.e)
			pr_scan_expr(st, nd.a, true)
		case ATTR_SUPER:
			pr_mark_global_attr(st, nd.b)
			pr_scan_expr(st, nd.a, false)
		case ATTR_SYS_ARGV, ATTR_MODULE_CONST:
			// No user objects involved.
		case ATTR_DYNAMIC:
			ot := nodes[nd.a].type
			// Record direct attribute reads `K.attr` on runtime class symbols (possible unbound method fetch).
			if nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 {
				if rc_idx, ok := st.rt_by_sym[nodes[nd.a].b]; ok {
					pr_mark_rt_cls_attr_read(st, rc_idx)
				}
			}
			if nd.b == st.dict_id {
				if st.in_get_ann_no_eval {
					pr_scan_expr(st, nd.a, false)
					return
				}
				// `type.__dict__` only reads the builtin type's namespace, never user/runtime classes.
				if nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 && symbols[nodes[nd.a].b].kind == .Builtin && symbols[nodes[nd.a].b].builtin == .Type {
					return
				}
				if pr_is_module_obj_expr(st, nd.a) {
					if !st.in_get_ann_no_eval { pr_note_mod_reflection(st, nd.a, nd.pos) }
					pr_scan_expr(st, nd.a, false)
					return
				}
				if ot != TY_INVALID && types[ot].kind == .Class_Obj {
					pr_mark_cls_all_slots(st, int(types[ot].a))
				} else if cid, ok := pr_node_inst_cid(nd.a); ok {
					// Instance.__dict__ holds instance fields, not class methods.
					pr_mark_cls_escapes(st, cid)
				} else if st.in_logging_record_dict && nodes[nd.a].kind == .Name && (intern_get(nodes[nd.a].a) == "rv" || intern_get(nodes[nd.a].a) == "record") {
					// `logging.Logger.makeRecord` / `*Style._format`: `LogRecord` instance `__dict__` holds instance fields only.
				} else if st.in_abc_update_abstract {
					// `abc.update_abstractmethods`: only checks `__isabstractmethod__` on `cls.__dict__`; abstract methods are never prunable.
				} else if pr_scope_reflect_receiver(st, nd.a, nd.pos) {
					// Handled via scoped reflection on receiver/hierarchy.
				} else if pr_may_be_user_obj(ot) && !st.in_get_ann_no_eval {
					pr_mark_computed_read_refl(st)
				}
				pr_scan_expr(st, nd.a, false)
			} else {
				if cid, ok := pr_node_static_cls_cid(nd.a); ok {
					pr_mark_cls_attr(st, cid, nd.b)
					pr_scan_expr(st, nd.a, false)
				} else if mi, kind := pr_resolve_mod_idx(st, nd.a, nd.pos); kind == .Py_Mod {
					pr_mark_mod_attr(st, mi, nd.b)
					pr_scan_expr(st, nd.a, true)
				} else if kind == .Native_Mod {
					pr_scan_expr(st, nd.a, true)
				} else {
					if pr_may_be_user_obj(ot) && !(nd.b == st.doc_id && st.in_dc_process_class) {
						pr_mark_global_attr(st, nd.b)
					}
					pr_scan_expr(st, nd.a, false)
				}
			}
		case:
			pr_scan_expr(st, nd.a, false)
		}
	case .Call:
		pr_scan_call(st, nd, allow_non_escaping)
	}
}

pr_scan_call :: proc(st: ^Prune_State, nd: Node, allow_non_escaping := false) {
	// 1. Direct static constructor: C(args)
	if nd.builtin == .None && Method(nd.d) == .Construct {
		cid := int(nd.e)
		pr_mark_cls_live(st, cid)
		pr_scan_expr(st, nd.a, true)
		if classes[cid].init != 0 {
			pr_mark_meth_live(st, classes[cid].init)
			ft := types[symbols[cmethods[classes[cid].init].sym].type]
			pr_scan_call_args_typed(st, nd, list_get(ft.b), 1)
		} else {
			pr_scan_call_args_typed(st, nd, nil, 0)
		}
		return
	}
	// 2. Dynamic constructor: C(args) on a hierarchy/dyn class
	if nd.builtin == .None && Method(nd.d) == .Construct_Dyn {
		cid := int(nd.e)
		pr_mark_cls_escapes(st, cid)
		pr_mark_cls_attr(st, cid, st.init_id)
		pr_mark_cls_attr(st, cid, st.new_id)
		pr_scan_expr(st, nd.a, false)
		pr_scan_call_args_typed(st, nd, nil, 0)
		return
	}
	// 3. Direct static method call: obj.m(args)
	if nd.builtin == .None && Method(nd.d) == .User_Direct {
		callee := nodes[nd.a]
		mi := nd.e
		pr_mark_meth_live(st, mi)
		pr_mark_cls_live(st, int(cmethods[mi].cls))
		pr_scan_expr(st, callee.a, true)
		ft := types[symbols[cmethods[mi].sym].type]
		pr_scan_call_args_typed(st, nd, list_get(ft.b), 1)
		return
	}
	// 4. super().m(args)
	if nd.builtin == .None && Method(nd.d) == .Super_Call {
		callee := nodes[nd.a]
		pr_mark_global_attr(st, callee.b)
		if nd.e != 0 {
			pr_mark_cls_escapes(st, int(nd.e))
		}
		pr_scan_expr(st, callee.a, false)
		pr_scan_call_args_typed(st, nd, nil, 0)
		return
	}
	// 5. Value/builtin method calls (Value_Method, List_Append, Dict_Keys, etc.)
	if nd.builtin == .None && nd.d != 0 && Method(nd.d) != .Call_Value {
		callee := nodes[nd.a]
		if callee.kind == .Attribute {
			pr_check_native_wrapper_name(st, callee.b)
			// `sys.modules.get("const", ...)` only observes that specific module.
			if intern_get(callee.b) == "get" && pr_is_sys_modules_expr(callee.a) {
				cargs := list_get(nd.b)
				if len(cargs) >= 1 {
					if mname, ok := pr_resolve_const_mod_name(st, cargs[0], nd.pos); ok {
						if mi, kind := pr_lookup_mod_by_name(st, mname); kind == .Py_Mod {
							if allow_non_escaping {
								pr_mark_mod_init_demanded(st, mi)
							} else {
								pr_mark_mod_escaped(st, mi)
							}
						}
						pr_scan_call_args_typed(st, nd, nil, 0)
						return
					}
				}
			}
			// Exact sound patterns on `obj.__dict__`:
			//   `obj.__dict__.get("const", ...)` / `.pop("const", ...)` / `.setdefault("const", ...)`
			//   `obj.__dict__.get(f"pfx_{...}", ...)`
			//   `__canopy_m.__dict__.update(...)` (synthetic module dict init)
			if nodes[callee.a].kind == .Attribute && nodes[callee.a].b == st.dict_id {
				mname := intern_get(callee.b)
				recv := nodes[callee.a].a
				// `obj.__dict__.update(d)` only writes instance attributes (class `__dict__` is a read-only
				// mappingproxy) and invokes `d.keys()`; it never reflects on class methods.
				if mname == "update" {
					pr_mark_global_attr(st, st.keys_id)
					pr_mark_global_attr(st, st.update_id)
					pr_scan_expr(st, recv, false)
					pr_scan_call_args_typed(st, nd, nil, 0)
					return
				}
				if pr_is_module_obj_expr(st, recv) {
					pr_scan_expr(st, recv, true)
					pr_scan_call_args_typed(st, nd, nil, 0)
					return
				}
				cargs := list_get(nd.b)
				if (mname == "get" || mname == "pop" || mname == "setdefault") && len(cargs) >= 1 {
					if nodes[cargs[0]].kind == .Str_Lit {
						if cid, ok := pr_node_static_cls_cid(recv); ok {
							pr_mark_cls_attr(st, cid, nodes[cargs[0]].a)
						} else if pr_may_be_user_obj(nodes[recv].type) {
							pr_mark_global_attr(st, nodes[cargs[0]].a)
						}
						pr_scan_expr(st, recv, false)
						for extra in cargs[1:] {
							pr_scan_expr(st, extra, false)
						}
						return
					}
					if pfx := pr_expr_str_prefix(cargs[0]); pfx != "" {
						pr_mark_global_prefix(st, pfx)
						pr_scan_expr(st, recv, false)
						pr_scan_call_args_typed(st, nd, nil, 0)
						return
					}
				}
			}
			// Exact sound patterns on `vars(obj)`:
			//   `vars(obj).get("const", ...)` / `.pop("const", ...)` / `.setdefault("const", ...)`
			if nodes[callee.a].kind == .Call && nodes[callee.a].builtin == .Vars && len(list_get(nodes[callee.a].b)) == 1 {
				mname := intern_get(callee.b)
				recv := list_get(nodes[callee.a].b)[0]
				if mname == "update" {
					pr_mark_global_attr(st, st.keys_id)
					pr_mark_global_attr(st, st.update_id)
					pr_scan_expr(st, recv, false)
					pr_scan_call_args_typed(st, nd, nil, 0)
					return
				}
				cargs := list_get(nd.b)
				if (mname == "get" || mname == "pop" || mname == "setdefault") && len(cargs) >= 1 {
					if nodes[cargs[0]].kind == .Str_Lit {
						if cid, ok := pr_node_static_cls_cid(recv); ok {
							pr_mark_cls_attr(st, cid, nodes[cargs[0]].a)
						} else if !pr_is_module_obj_expr(st, recv) && pr_may_be_user_obj(nodes[recv].type) {
							pr_mark_global_attr(st, nodes[cargs[0]].a)
						}
						pr_scan_expr(st, recv, false)
						for extra in cargs[1:] {
							pr_scan_expr(st, extra, false)
						}
						return
					}
					if pfx := pr_expr_str_prefix(cargs[0]); pfx != "" {
						pr_mark_global_prefix(st, pfx)
						pr_scan_expr(st, recv, false)
						pr_scan_call_args_typed(st, nd, nil, 0)
						return
					}
				}
			}
			if callee.b == st.update_id {
				// `d.update(m)` invokes m.keys() when m is a user mapping
				pr_mark_global_attr(st, st.keys_id)
			}
			if cid, ok := pr_node_static_cls_cid(callee.a); ok {
				pr_mark_cls_attr(st, cid, callee.b)
				pr_scan_expr(st, callee.a, false)
			} else if mi, kind := pr_resolve_mod_idx(st, callee.a, nd.pos); kind == .Py_Mod {
				pr_mark_mod_attr(st, mi, callee.b)
				pr_scan_expr(st, callee.a, true)
			} else if kind == .Native_Mod {
				pr_scan_expr(st, callee.a, true)
			} else {
				if pr_may_be_user_obj(nodes[callee.a].type) {
					pr_mark_global_attr(st, callee.b)
				}
				pr_scan_expr(st, callee.a, false)
			}
		} else {
			pr_scan_expr(st, nd.a, false)
		}
		pr_scan_call_args_typed(st, nd, nil, 0)
		return
	}
	// 6. Call through a Value (closure, bound method, class object, callable object)
	if nd.builtin == .None && Method(nd.d) == .Call_Value {
		// Handle slot-wrapped `_collections_abc._check_methods(C, *lit_methods)` cleanly
		// without triggering `computed_read_refl` via `pr_mark_tmpl_dyn`.
		if nodes[nd.a].kind == .Name && nodes[nd.a].b != 0 {
			if st.rc_alias_syms[nodes[nd.a].b] {
				args := list_get(nd.b)
				pr_mark_deferred_sym(st, nodes[nd.a].b)
				if nd.c == 0 && len(args) == 1 {
					if !pr_scope_runtime_checkable_arg(st, args[0], nd.pos) {
						pr_mark_computed_read_refl(st)
					}
				} else {
					pr_mark_computed_read_refl(st)
				}
				pr_scan_call_args_typed(st, nd, nil, 0)
				return
			}
			if st.gm_alias_syms[nodes[nd.a].b] {
				args := list_get(nd.b)
				pr_mark_deferred_sym(st, nodes[nd.a].b)
				if len(args) >= 1 {
					if !pr_scope_reflect_receiver(st, args[0], nd.pos) {
						pr_mark_computed_read_refl(st)
						pr_mark_all_mods_opaque(st)
					}
				} else {
					pr_mark_computed_read_refl(st)
					pr_mark_all_mods_opaque(st)
				}
				pr_scan_call_args_typed(st, nd, nil, 0)
				return
			}
			if tis, is_slot := st.slot_tmpls_of_sym[nodes[nd.a].b]; is_slot && len(tis) == 1 {
				di := ck_tmpls[tis[0]].dyn_inst
				if di >= 0 && pr_is_lib_check_methods(di) {
					args := list_get(nd.b)
					all_lit := nd.c == 0 && len(args) >= 1
					if all_lit {
						for k := 1; k < len(args); k += 1 {
							if nodes[args[k]].kind != .Str_Lit {
								all_lit = false
								break
							}
						}
					}
					pr_mark_inst(st, di)
					if all_lit {
						for k := 1; k < len(args); k += 1 {
							pr_mark_global_attr(st, nodes[args[k]].a)
						}
					} else {
						pr_mark_computed_read_refl(st)
					}
					pr_scan_call_args_typed(st, nd, nil, 0)
					return
				}
				if di >= 0 && pr_is_lib_runtime_checkable(di) {
					args := list_get(nd.b)
					pr_mark_inst(st, di)
					if nd.c == 0 && len(args) == 1 {
						if !pr_scope_runtime_checkable_arg(st, args[0], nd.pos) {
							pr_mark_computed_read_refl(st)
						}
					} else {
						pr_mark_computed_read_refl(st)
					}
					pr_scan_call_args_typed(st, nd, nil, 0)
					return
				}
				if di >= 0 && pr_is_lib_inspect_getmembers(di) {
					args := list_get(nd.b)
					pr_mark_inst(st, di)
					if len(args) >= 1 {
						if !pr_scope_reflect_receiver(st, args[0], nd.pos) {
							pr_mark_computed_read_refl(st)
							pr_mark_all_mods_opaque(st)
						}
					} else {
						pr_mark_computed_read_refl(st)
						pr_mark_all_mods_opaque(st)
					}
					pr_scan_call_args_typed(st, nd, nil, 0)
					return
				}
				if di >= 0 && pr_is_lib_functools_wraps(di) {
					args := list_get(nd.b)
					pr_mark_inst(st, di)
					pr_mark_global_attr(st, st.update_id)
					if !(nd.c == 0 && len(args) == 1) {
						pr_mark_computed_read_refl(st)
					}
					pr_scan_call_args_typed(st, nd, nil, 0)
					return
				}
				if di >= 0 && pr_is_lib_functools_update_wrapper(di) {
					args := list_get(nd.b)
					pr_mark_inst(st, di)
					pr_mark_global_attr(st, st.update_id)
					if !(nd.c == 0 && len(args) == 2) {
						pr_mark_computed_read_refl(st)
					}
					pr_scan_call_args_typed(st, nd, nil, 0)
					return
				}
			}
		}
		pr_check_metaclass_call(st, nd)
		pr_scan_expr(st, nd.a, false)
		pr_scan_call_args_typed(st, nd, nil, 0)
		return
	}
	// 7. Direct call to a user/stdlib function (`em_user_call`)
	if nd.builtin == .None && nd.d == 0 {
		pr_check_metaclass_call(st, nd)
		callee := nodes[nd.a]
		if !(.Bad_Arity in nd.flags) && callee.kind == .Name && callee.b != 0 {
			ii := emf_inst_index(callee.b)
			if ii >= 0 {
				// Exact sound summary of CPython Lib's `_collections_abc._check_methods(C, *methods)`:
				// it only inspects `B.__dict__` for the method names passed in `*methods`.
				if pr_is_lib_check_methods(ii) {
					args := list_get(nd.b)
					all_lit := nd.c == 0 && len(args) >= 1
					if all_lit {
						for k := 1; k < len(args); k += 1 {
							if nodes[args[k]].kind != .Str_Lit {
								all_lit = false
								break
							}
						}
					}
					pr_mark_inst(st, ii)
					if all_lit {
						st.inst_scanned[ii] = true
						for k := 1; k < len(args); k += 1 {
							pr_mark_global_attr(st, nodes[args[k]].a)
						}
					} else {
						pr_mark_computed_read_refl(st)
					}
					pr_scan_call_args_typed(st, nd, nil, 0)
					return
				}
				// Exact sound summary of CPython Lib's `os._get_exports_list(module)`:
				// when called on a module object, it only lists module attributes, never user classes.
				if pr_is_lib_os_get_exports_list(ii) {
					args := list_get(nd.b)
					if nd.c == 0 && len(args) == 1 && pr_is_module_obj_expr(st, args[0]) {
						pr_mark_inst(st, ii)
						st.inst_scanned[ii] = true
						pr_scan_call_args_typed(st, nd, nil, 0)
						return
					}
				}
				// Exact sound summary of CPython Lib's `typing.runtime_checkable(cls)`:
				// only reflects on the class argument `cls`, not unrelated classes.
				if pr_is_lib_runtime_checkable(ii) {
					args := list_get(nd.b)
					pr_mark_inst(st, ii)
					if nd.c == 0 && len(args) == 1 {
						if !pr_scope_runtime_checkable_arg(st, args[0], nd.pos) {
							pr_mark_computed_read_refl(st)
						}
					} else {
						pr_mark_computed_read_refl(st)
					}
						pr_scan_call_args_typed(st, nd, nil, 0)
						return
				}
				// Exact sound summary of CPython Lib's `inspect.getmembers(obj, pred)` / `getmembers_static`:
				// only reflects on its first argument `obj`, not unrelated classes or modules.
				if pr_is_lib_inspect_getmembers(ii) {
					args := list_get(nd.b)
					pr_mark_inst(st, ii)
					if !st.in_inspect_getmembers {
						if len(args) >= 1 {
							if !pr_scope_reflect_receiver(st, args[0], nd.pos) {
								pr_mark_computed_read_refl(st)
								pr_mark_all_mods_opaque(st)
							}
						} else {
							pr_mark_computed_read_refl(st)
							pr_mark_all_mods_opaque(st)
						}
					}
					pr_scan_call_args_typed(st, nd, nil, 0)
					return
				}
				// Exact sound summary of CPython Lib's `functools.update_wrapper(wrapper, wrapped)`:
				// with default `assigned=WRAPPER_ASSIGNMENTS` (all dunders) and `updated=WRAPPER_UPDATES`
				// (`__dict__` on function objects), it never reflects on arbitrary class methods.
				if pr_is_lib_functools_update_wrapper(ii) {
					args := list_get(nd.b)
					pr_mark_inst(st, ii)
					pr_mark_global_attr(st, st.update_id)
					if !(nd.c == 0 && len(args) == 2) {
						pr_mark_computed_read_refl(st)
					}
					pr_scan_call_args_typed(st, nd, nil, 0)
					return
				}
				if pr_is_lib_functools_wraps(ii) {
					args := list_get(nd.b)
					pr_mark_inst(st, ii)
					pr_mark_global_attr(st, st.update_id)
					if !(nd.c == 0 && len(args) == 1) {
						pr_mark_computed_read_refl(st)
					}
					pr_scan_call_args_typed(st, nd, nil, 0)
					return
				}
				// Exact sound summary of CPython Lib's `annotationlib.get_annotations(obj, *, ..., eval_str=False, ...)`:
				// `eval()`, `sys.modules`, `vars()`, and `obj.__dict__` only run when `eval_str` is truthy.
				if pr_is_lib_get_annotations(ii) {
					args := list_get(nd.b)
					may_eval := len(args) > 1
					if !may_eval {
						kws := list_get(nd.c)
						for k := 0; k + 1 < len(kws); k += 2 {
							if kws[k] == 0 {
								may_eval = true
								break
							}
							if intern_get(kws[k]) == "eval_str" {
								vn := nodes[kws[k + 1]]
								if !(vn.kind == .Bool_Lit && vn.a == 0) {
									may_eval = true
									break
								}
							}
						}
					}
					if may_eval {
						pr_mark_get_ann_eval_str(st)
					}
					pr_mark_inst(st, ii)
					pr_scan_call_args_typed(st, nd, nil, 0)
					return
				}
				if mo_idx, is_mo := st.mod_obj_of_inst[ii]; is_mo {
					if allow_non_escaping {
						pr_mark_inst(st, ii)
					} else {
						pr_mark_mod_escaped(st, st.mod_objs[mo_idx].mod_idx)
					}
					return
				}
				pr_mark_inst(st, ii)
				ft := types[symbols[callee.b].type]
				pr_scan_call_args_typed(st, nd, list_get(ft.b), 0)
				return
			}
		}
		pr_scan_call_args_typed(st, nd, nil, 0)
		return
	}
	// 8. Attribute reflection builtins: hasattr / getattr / setattr / delattr
	if nd.builtin == .Hasattr || nd.builtin == .Getattr || nd.builtin == .Setattr || nd.builtin == .Delattr {
		args := list_get(nd.b)
		if len(args) >= 2 {
			ot := nodes[args[0]].type
			cname: u32 = 0
			if nodes[args[1]].kind == .Str_Lit {
				cname = nodes[args[1]].a
			} else if nodes[args[1]].kind == .Name && nodes[args[1]].b != 0 {
				if cs, is_cs := st.const_str_globals[nodes[args[1]].b]; is_cs {
					cname = cs
				}
			}
			if cname != 0 {
				if cname == st.doc_id && nd.builtin != .Setattr && nd.builtin != .Delattr && pr_can_be_dataclass_doc_target(st, args[0], nd.pos) {
					pr_mark_doc_attr_read(st)
				}
				if cname == st.dict_id {
					if st.in_get_ann_no_eval {
						// Unreachable when eval_str=False in annotationlib.get_annotations.
					} else if ot != TY_INVALID && types[ot].kind == .Class_Obj {
						pr_mark_cls_all_slots(st, int(types[ot].a))
					} else if cid, ok := pr_node_inst_cid(args[0]); ok {
						pr_mark_cls_escapes(st, cid)
					} else if pr_scope_reflect_receiver(st, args[0], nd.pos) {
						// Scoped reflection on receiver/hierarchy.
					} else if pr_may_be_user_obj(ot) && !st.in_get_ann_no_eval {
						pr_mark_computed_read_refl(st)
					}
				} else if nd.d == ATTR_FIELD {
					if cid, ok := pr_node_inst_cid(args[0]); ok {
						pr_mark_cls_live(st, cid)
					}
				} else if mi, kind := pr_resolve_mod_idx(st, args[0], nd.pos); kind == .Py_Mod {
					if nd.builtin == .Setattr {
						pr_mark_mod_init_demanded(st, mi)
					} else {
						pr_mark_mod_attr(st, mi, cname)
					}
					pr_scan_expr(st, args[0], true)
					for extra_arg in args[2:] {
						pr_scan_expr(st, extra_arg, false)
					}
					return
				} else if kind == .Native_Mod {
					pr_scan_expr(st, args[0], true)
					for extra_arg in args[2:] {
						pr_scan_expr(st, extra_arg, false)
					}
					return
				} else {
					if cid, ok := pr_node_static_cls_cid(args[0]); ok {
						pr_mark_cls_attr(st, cid, cname)
					} else if pr_may_be_user_obj(ot) {
						pr_mark_global_attr(st, cname)
					}
				}
				allow_recv := nd.d == ATTR_FIELD || nd.builtin == .Hasattr
				pr_scan_expr(st, args[0], allow_recv)
				for extra_arg in args[2:] {
					pr_scan_expr(st, extra_arg, false)
				}
				return
			}
			// Computed attribute name (ATTR_COMPUTED)
			if pfx := pr_expr_str_prefix(args[1]); pfx != "" {
				pr_mark_global_prefix(st, pfx)
			} else if st.const_loop_name != 0 && nodes[args[1]].kind == .Name && nodes[args[1]].a == st.const_loop_name {
				for item in list_get(st.const_loop_items) {
					if cid, ok := pr_node_static_cls_cid(args[0]); ok {
						pr_mark_cls_attr(st, cid, nodes[item].a)
					} else if pr_may_be_user_obj(ot) {
						pr_mark_global_attr(st, nodes[item].a)
					}
				}
			} else if cid, ok := pr_node_static_cls_cid(args[0]); ok {
				pr_mark_cls_all_slots(st, cid)
			} else if nd.builtin == .Setattr {
				if r_mi, r_kind := pr_resolve_mod_idx(st, args[0], nd.pos); r_kind == .Py_Mod {
					// `setattr(mod, k, v)` only writes into `mod`'s namespace; it does not read existing exports.
					pr_mark_mod_init_demanded(st, r_mi)
				} else if r_kind == .Native_Mod {
					// Native module setattr
				} else if pr_is_module_obj_expr(st, args[0]) {
					// Dynamic module setattr writes into the module without reading unrelated module exports.
				} else if pr_scope_reflect_receiver(st, args[0], nd.pos) {
					// Scoped receiver
				} else if pr_may_be_user_obj(ot) {
					pr_mark_computed_set_refl(st)
				}
			} else if st.in_abc_update_abstract {
				// `abc.update_abstractmethods` only looks up names in `__abstractmethods__` (already preserved via `abstract_names`).
			} else if st.in_get_parent_path {
				// `importlib._bootstrap_external._NamespacePath._get_parent_path` only reads `'path'` on `sys` or `'__path__'` on parent packages.
				pr_mark_global_attr(st, intern("path"))
				pr_mark_global_attr(st, intern("__path__"))
			} else if st.in_cffi_global_cache {
				// `cffi.model.global_cache` only looks up `"new_*"` type constructors on `ffi._backend`.
				pr_mark_global_prefix(st, "new_")
			} else if pr_scope_reflect_receiver(st, args[0], nd.pos) {
				// Scoped to known module, runtime class, or self/cls hierarchy.
			} else if pr_may_be_user_obj(ot) {
				if nd.builtin == .Setattr || nd.builtin == .Delattr {
					// setattr/delattr can only trigger data descriptors (@property), never plain methods.
					pr_mark_computed_set_refl(st)
				} else {
					pr_mark_computed_read_refl(st)
				}
			}
		}
		pr_scan_call_args_typed(st, nd, nil, 0)
		return
	}
	// 9. type(...) (check 3-arg metaclass creation)
	if nd.builtin == .Type {
		pr_check_metaclass_call(st, nd)
		pr_scan_call_args_typed(st, nd, nil, 0)
		return
	}
	// 10. Builtins that invoke non-dunder protocol methods implicitly at run time
	#partial switch nd.builtin {
	case .Dict:
		// `dict(m)` invokes m.keys() on a user mapping
		pr_mark_global_attr(st, st.keys_id)
	case .Print:
		// `print(..., file=obj)` invokes obj.write(...) and obj.flush()
		kws := list_get(nd.c)
		for i := 0; i + 1 < len(kws); i += 2 {
			if kws[i] == 0 || kws[i] == st.file_kw_id {
				pr_mark_global_attr(st, st.write_id)
				pr_mark_global_attr(st, st.flush_id)
				break
			}
		}
	case .Yield_From, .Await:
		// `yield from` / `await` may invoke send(), throw(), close() on the delegate
		pr_mark_global_attr(st, st.send_id)
		pr_mark_global_attr(st, st.throw_id)
		pr_mark_global_attr(st, st.close_id)
	case .Mod_Star:
		args := list_get(nd.b)
		if len(args) >= 2 {
			pr_note_mod_reflection(st, args[1], nd.pos)
		}
	case .Eval, .Exec:
		if !pr_is_safe_lib_eval_exec(nd.pos) && !st.in_get_ann_no_eval {
			pr_mark_all_reflection(st)
			pr_mark_all_mods_opaque(st)
			pr_mark_live_globals_all(st)
		}
	case .Globals:
		pr_mark_live_globals_all(st)
	case .Vars:
		args := list_get(nd.b)
		if len(args) == 1 {
			if st.in_get_ann_no_eval {
				// Unreachable when eval_str=False in annotationlib.get_annotations.
			} else if cid, ok := pr_node_static_cls_cid(args[0]); ok {
				pr_mark_cls_all_slots(st, cid)
			} else if pr_scope_reflect_receiver(st, args[0], nd.pos) {
				// Scoped to known module, runtime class, or self/cls hierarchy.
			} else if pr_may_be_user_obj(nodes[args[0]].type) {
				pr_mark_computed_read_refl(st)
			}
		}
	case .Misc_Fn:
		if nodes[nd.a].kind == .Name && intern_get(nodes[nd.a].a) == "dir" {
			args := list_get(nd.b)
			if len(args) == 1 {
				if cid, ok := pr_node_static_cls_cid(args[0]); ok {
					pr_mark_cls_all_slots(st, cid)
				} else if pr_scope_reflect_receiver(st, args[0], nd.pos) {
					// Scoped to known module, runtime class, or self/cls hierarchy.
				} else if pr_may_be_user_obj(nodes[args[0]].type) {
					pr_mark_computed_read_refl(st)
				}
			}
		}
	}
	// 11. All other builtins (len, isinstance, sorted, closure, etc.)
	// `__canopy_mod_set(__canopy_m, "name", val)` only populates a module dict;
	// registering `_collections_abc._check_methods` there is not a dynamic non-literal call.
	if nodes[nd.a].kind == .Name && intern_get(nodes[nd.a].a) == "__canopy_mod_set" {
		args := list_get(nd.b)
		if len(args) == 3 && nodes[args[2]].kind == .Name && nodes[args[2]].b != 0 {
			if st.rc_alias_syms[nodes[args[2]].b] {
				pr_scan_expr(st, args[0], false)
				pr_scan_expr(st, args[1], false)
				pr_mark_deferred_sym(st, nodes[args[2]].b)
				return
			}
			if st.gm_alias_syms[nodes[args[2]].b] {
				pr_scan_expr(st, args[0], false)
				pr_scan_expr(st, args[1], false)
				pr_mark_deferred_sym(st, nodes[args[2]].b)
				return
			}
			sym2 := symbols[nodes[args[2]].b]
			ti := -1
			if sym2.kind == .Func {
				ti = emf_tmpl_of_sym(nodes[args[2]].b)
			} else if sym2.kind == .Global {
				if tis, is_slot := st.slot_tmpls_of_sym[nodes[args[2]].b]; is_slot && len(tis) == 1 {
					ti = tis[0]
				}
			}
			if ti >= 0 && ck_tmpls[ti].dyn_inst >= 0 && (pr_is_lib_check_methods(ck_tmpls[ti].dyn_inst) || pr_is_lib_runtime_checkable(ck_tmpls[ti].dyn_inst) || pr_is_lib_inspect_getmembers(ck_tmpls[ti].dyn_inst) || pr_is_lib_functools_wraps(ck_tmpls[ti].dyn_inst) || pr_is_lib_functools_update_wrapper(ck_tmpls[ti].dyn_inst)) {
				pr_scan_expr(st, args[0], false)
				pr_scan_expr(st, args[1], false)
				pr_mark_tmpl_dyn(st, ti, false)
				return
			}
		}
	}
	pr_scan_call_args_typed(st, nd, nil, 0)
}

pr_scan_cbody :: proc(st: ^Prune_State, rc_idx: int) {
	rc := &st.rt_classes[rc_idx]
	inst := ck_insts[rc.cbody_inst]
	fn := nodes[inst.node]
	saved_ret := st.cur_ret_type
	st.cur_ret_type = TY_INVALID
	pr_scan_params_defaults(st, fn.b)

	stmts := list_get(fn.c)
	body_stmts := stmts[:len(stmts) - 1]
	for s, si in body_stmts {
		if rc.skip_stmts[si] {
			continue
		}
		pr_scan_stmt(st, s)
	}
	if rc.ns_param == 0 {
		ret_dict := nodes[stmts[len(stmts) - 1]].a
		items := list_get(nodes[ret_dict].a)
		for pair := 0; pair + 1 < len(items); pair += 2 {
			if rc.skip_pairs[pair] {
				continue
			}
			// Non-prunable (e.g. decorated) __init_subclass__ outside Lib random.py
			if !is_dict_unpack_key(items[pair]) && nodes[items[pair]].kind == .Str_Lit && nodes[items[pair]].a == st.init_subclass_id {
				if !pr_is_lib_random_init_subclass(fn.pos) {
					pr_mark_user_init_subclass(st)
				}
			}
			pr_scan_expr(st, items[pair], false)
			pr_scan_expr(st, items[pair + 1], false)
		}
	}
	for aname in rc.abstract_names {
		pr_mark_global_attr(st, aname)
	}
	st.cur_ret_type = saved_ret
}

// Rewrites pruned runtime class body functions by replacing pruned method assignments with `pass`
// and omitting their entries from the returned namespace Dict_Display.
pr_apply_rt_pruning :: proc(st: ^Prune_State) {
	for rc in st.rt_classes {
		if !st.inst_live[rc.cbody_inst] || len(rc.methods) == 0 {
			continue
		}
		any_pruned := false
		for m in rc.methods {
			if !m.live {
				any_pruned = true
				break
			}
		}
		if !any_pruned {
			continue
		}
		inst := ck_insts[rc.cbody_inst]
		fn := nodes[inst.node]
		stmts := list_get(fn.c)
		new_stmts := make([dynamic]u32, len(stmts), context.temp_allocator)
		copy(new_stmts[:], stmts)
		pruned_pairs := make(map[int]bool, len(rc.methods), context.temp_allocator)
		for m in rc.methods {
			if m.live {
				continue
			}
			new_stmts[m.stmt_idx] = node_add(Node{kind = .Pass, pos = nodes[stmts[m.stmt_idx]].pos})
			if m.store_idx >= 0 {
				if m.prop_stub {
					// Keep read-only data descriptor stub `property(None)` so dynamic setattr/delattr
					// still raises AttributeError without compiling or calling the dead getter `fget`.
					store_nd := nodes[stmts[m.store_idx]]
					rhs_call := store_nd.b
					none_nd := node_add(Node{kind = .None_Lit, pos = nodes[rhs_call].pos, type = TY_NONE})
					nodes[rhs_call].b = list_add([]u32{none_nd})
				} else {
					new_stmts[m.store_idx] = node_add(Node{kind = .Pass, pos = nodes[stmts[m.store_idx]].pos})
				}
			}
			if m.dict_pair >= 0 {
				pruned_pairs[m.dict_pair] = true
			}
		}
		if rc.ns_param == 0 && len(pruned_pairs) > 0 {
			ret_node := new_stmts[len(new_stmts) - 1]
			dict_node := nodes[ret_node].a
			items := list_get(nodes[dict_node].a)
			kept := make([dynamic]u32, 0, len(items), context.temp_allocator)
			for pair := 0; pair + 1 < len(items); pair += 2 {
				if pruned_pairs[pair] {
					continue
				}
				append(&kept, items[pair], items[pair + 1])
			}
			nodes[dict_node].a = list_add(kept[:]) if len(kept) > 0 else 0
		}
		nodes[inst.node].c = list_add(new_stmts[:])
	}
}

pr_scan_mod_obj :: proc(st: ^Prune_State, mo_idx: int) {
	mo := &st.mod_objs[mo_idx]
	inst := ck_insts[mo.inst_idx]
	fn := nodes[inst.node]
	saved_ret := st.cur_ret_type
	st.cur_ret_type = TY_INVALID
	fn_stmts := list_get(fn.c)
	for s in fn_stmts {
		if s == mo.if_node {
			pr_scan_expr(st, nodes[s].a, false)
			if_stmts := list_get(nodes[s].b)
			for is, si in if_stmts {
				if mo.skip_stmts[si] {
					continue
				}
				pr_scan_stmt(st, is)
			}
			pr_scan_stmts(st, nodes[s].c)
		} else {
			pr_scan_stmt(st, s)
		}
	}
	st.cur_ret_type = saved_ret
}

pr_apply_mod_obj_pruning :: proc(st: ^Prune_State) {
	for mo in st.mod_objs {
		if !st.inst_live[mo.inst_idx] || len(mo.skip_stmts) == 0 {
			continue
		}
		live_stmt := make(map[int]bool, len(mo.entries), context.temp_allocator)
		for e in mo.entries {
			if e.live {
				live_stmt[e.stmt_idx] = true
			}
		}
		any_pruned := false
		for si in mo.skip_stmts {
			if !live_stmt[si] {
				any_pruned = true
				break
			}
		}
		if !any_pruned {
			continue
		}
		stmts := list_get(nodes[mo.if_node].b)
		new_stmts := make([dynamic]u32, len(stmts), context.temp_allocator)
		copy(new_stmts[:], stmts)
		for si in mo.skip_stmts {
			if !live_stmt[si] {
				new_stmts[si] = node_add(Node{kind = .Pass, pos = nodes[stmts[si]].pos})
			}
		}
		nodes[mo.if_node].b = list_add(new_stmts[:])
	}
}

Prune_Work_Item :: struct {
	is_meth: bool,
	idx:     int,
}

Prune_Round_Ctx :: struct {
	base_st: ^Prune_State,
	work:    []Prune_Work_Item,
	logs:    []Prune_Log,
}

pr_scan_one_item :: proc(st: ^Prune_State, item: Prune_Work_Item) {
	if item.is_meth {
		cm := cmethods[item.idx]
		fn := nodes[cm.node]
		saved_ret := st.cur_ret_type
		saved_scid, saved_self := st.cur_static_cid, st.cur_self_name
		saved_mv_n := st.mod_obj_var_n
		st.cur_ret_type = Type_Id(types[symbols[cm.sym].type].a)
		st.cur_static_cid = int(cm.cls)
		st.mod_obj_var_n = 0
		params := list_get(fn.b)
		st.cur_self_name = params[0] if len(params) >= 3 else 0
		pr_scan_params_defaults(st, fn.b)
		pr_scan_stmts(st, fn.c)
		st.cur_ret_type = saved_ret
		st.cur_static_cid, st.cur_self_name = saved_scid, saved_self
		st.mod_obj_var_n = saved_mv_n
		return
	}
	if rc_idx, is_cb := st.cbody_of_inst[item.idx]; is_cb {
		pr_scan_cbody(st, rc_idx)
	} else if mo_idx, is_mo := st.mod_obj_of_inst[item.idx]; is_mo {
		pr_scan_mod_obj(st, mo_idx)
	} else {
		inst := ck_insts[item.idx]
		fn := nodes[inst.node]
		// Private CPython Lib helpers whose bodies only run on module objects / dunders when
		// only marked live via their enclosing module's globals() slot registration.
		if pr_is_lib_os_get_exports_list(item.idx) {
			return
		}
		if pr_is_lib_check_methods(item.idx) {
			return
		}
		if pr_is_scoped_lib_getattr_lambda(item.idx) {
			p := path_at(fn.pos)
			if strings.has_suffix(p, "codecs.py") {
				pr_mark_io_stream_attrs(st)
			}
			return
		}
		saved_ret := st.cur_ret_type
		saved_scid := st.cur_static_cid
		saved_rc, saved_self := st.cur_rt_cls, st.cur_self_name
		saved_mv_n, saved_in_rc := st.mod_obj_var_n, st.in_runtime_checkable
		saved_in_fw, saved_in_fu := st.in_functools_wraps, st.in_functools_upd_wrap
		saved_in_gm := st.in_inspect_getmembers
		saved_in_sm, saved_in_lr, saved_in_aa := st.in_safe_sys_modules, st.in_logging_record_dict, st.in_abc_update_abstract
		saved_in_gp, saved_in_cg, saved_in_ga := st.in_get_parent_path, st.in_cffi_global_cache, st.in_get_ann_no_eval
		saved_in_dc, saved_in_doc_cp := st.in_dc_process_class, st.in_doc_copy_fn
		saved_si_n := st.self_inst_var_n
		st.cur_static_cid = -1
		st.cur_ret_type = Type_Id(types[symbols[inst.sym].type].a)
		st.mod_obj_var_n = 0
		st.self_inst_var_n = 0
		st.in_runtime_checkable = pr_is_lib_runtime_checkable(item.idx)
		st.in_functools_wraps = pr_is_lib_functools_wraps(item.idx)
		st.in_functools_upd_wrap = pr_is_lib_functools_update_wrapper(item.idx)
		st.in_inspect_getmembers = pr_is_lib_inspect_getmembers(item.idx)
		st.in_safe_sys_modules = false
		st.in_logging_record_dict = false
		st.in_abc_update_abstract = false
		st.in_get_parent_path = false
		st.in_cffi_global_cache = false
		st.in_get_ann_no_eval = pr_is_lib_get_annotations(item.idx) && !st.get_ann_eval_str
		st.in_dc_process_class = false
		st.in_doc_copy_fn = false
		if source_is_combined {
			fp := path_at(fn.pos)
			ft := pr_display_text(nodes[ck_tmpls[inst.tmpl].node].a)
			if ld_in_lib(fp) {
				if strings.has_suffix(fp, "_bootstrap.py") && (ft == "_setup" || ft == "_load_unlocked") {
					st.in_safe_sys_modules = true
				} else if strings.has_suffix(fp, "_bootstrap_external.py") && strings.has_suffix(ft, "_get_parent_path") {
					st.in_safe_sys_modules = true
					st.in_get_parent_path = true
				} else if strings.has_suffix(fp, "enum.py") && ft == "global_enum" {
					st.in_safe_sys_modules = true
				} else if strings.has_suffix(fp, "dataclasses.py") && (ft == "_process_class" || ft == "_get_type_from_annotation") {
					st.in_safe_sys_modules = true
					if ft == "_process_class" {
						st.in_dc_process_class = true
					}
				} else if (strings.has_suffix(fp, "logging/__init__.py") || strings.has_suffix(fp, "logging\\__init__.py")) && (strings.has_suffix(ft, "makeRecord") || strings.has_suffix(ft, "_format")) {
					st.in_logging_record_dict = true
				} else if strings.has_suffix(fp, "abc.py") && ft == "update_abstractmethods" {
					st.in_abc_update_abstract = true
				} else if strings.has_suffix(fp, "types.py") && strings.has_suffix(ft, "__init__") {
					st.in_doc_copy_fn = true
				} else if strings.has_suffix(fp, "typing.py") && strings.has_suffix(ft, "__init__") {
					st.in_doc_copy_fn = true
				} else if strings.has_suffix(fp, "reprlib.py") && (strings.has_suffix(ft, "decorating_function") || ft == "recursive_repr") {
					st.in_doc_copy_fn = true
				}
			} else if strings.contains(fp, "site-packages") && (strings.has_suffix(fp, "cffi/model.py") || strings.has_suffix(fp, "cffi\\model.py")) && ft == "global_cache" {
				st.in_cffi_global_cache = true
			}
		}
		if owner_rc, has_owner := st.rt_owner_of_inst[item.idx]; has_owner {
			st.cur_rt_cls = owner_rc
			st.cur_self_name = 0
			params := list_get(fn.b)
			// First non-env parameter (lifted closures may prepend `__canopy_env`).
			for k := 0; k + 2 < len(params); k += 3 {
				pn := intern_get(params[k])
				if strings.has_prefix(pn, "__canopy_env") {
					continue
				}
				st.cur_self_name = params[k]
				break
			}
		} else {
			st.cur_rt_cls = -1
			if st.in_runtime_checkable {
				params := list_get(fn.b)
				st.cur_self_name = params[0] if len(params) >= 3 else 0
			} else {
				st.cur_self_name = 0
			}
		}
		pr_scan_params_defaults(st, fn.b)
		pr_scan_stmts(st, fn.c)
		st.cur_ret_type = saved_ret
		st.cur_static_cid = saved_scid
		st.cur_rt_cls, st.cur_self_name = saved_rc, saved_self
		st.mod_obj_var_n, st.in_runtime_checkable = saved_mv_n, saved_in_rc
		st.in_functools_wraps, st.in_functools_upd_wrap = saved_in_fw, saved_in_fu
		st.in_inspect_getmembers = saved_in_gm
		st.in_safe_sys_modules, st.in_logging_record_dict, st.in_abc_update_abstract = saved_in_sm, saved_in_lr, saved_in_aa
		st.in_get_parent_path, st.in_cffi_global_cache, st.in_get_ann_no_eval = saved_in_gp, saved_in_cg, saved_in_ga
		st.in_dc_process_class, st.in_doc_copy_fn = saved_in_dc, saved_in_doc_cp
		st.self_inst_var_n = saved_si_n
	}
}

pr_round_worker :: proc(worker_id: int, start: int, end: int, user_data: rawptr) {
	ctx := (^Prune_Round_Ctx)(user_data)
	lst := ctx.base_st^
	lst.log = &ctx.logs[worker_id]
	for i in start ..< end {
		pr_scan_one_item(&lst, ctx.work[i])
	}
}

pr_merge_logs :: proc(st: ^Prune_State, logs: []Prune_Log) {
	for &lg in logs {
		if lg.all_reflection {
			pr_mark_all_reflection(st)
		}
		if lg.all_mods_opaque {
			pr_mark_all_mods_opaque(st)
		}
		if lg.dataclass_mods_opaque {
			pr_mark_dataclass_mods_opaque(st)
		}
		if lg.enum_mods_opaque {
			pr_mark_enum_mods_opaque(st)
		}
		if lg.computed_read_refl {
			pr_mark_computed_read_refl(st)
		}
		if lg.computed_set_refl {
			pr_mark_computed_set_refl(st)
		}
		if lg.has_custom_metaclass {
			pr_mark_custom_metaclass(st)
		}
		if lg.has_user_init_subclass {
			pr_mark_user_init_subclass(st)
		}
		if lg.io_wrappers {
			pr_mark_io_stream_attrs(st)
		}
		if lg.live_globals_all {
			pr_mark_live_globals_all(st)
		}
		if lg.sys_modules_dyn {
			pr_mark_sys_modules_dyn(st)
		}
		if lg.warning_exports {
			pr_mark_warning_exports(st)
		}
		if lg.get_ann_eval_str {
			pr_mark_get_ann_eval_str(st)
		}
		if lg.doc_attr_read {
			pr_mark_doc_attr_read(st)
		}
		for ii in lg.insts {
			pr_mark_inst(st, ii)
		}
		for mi in lg.meth_live {
			pr_mark_meth_live(st, mi)
		}
		for mi in lg.meth_slot {
			pr_mark_meth_slot(st, mi)
		}
		for cid in lg.cls_live {
			pr_mark_cls_live(st, cid)
		}
		for cid in lg.cls_escapes {
			pr_mark_cls_escapes(st, cid)
		}
		for cid in lg.cls_all_slots {
			pr_mark_cls_all_slots(st, cid)
		}
		for ca in lg.cls_attrs {
			pr_mark_cls_attr(st, ca.cid, ca.attr)
		}
		for a in lg.global_attrs {
			pr_mark_global_attr(st, a)
		}
		for pfx in lg.global_prefixes {
			pr_mark_global_prefix(st, pfx)
		}
		for rc_idx in lg.rt_used {
			pr_mark_rt_used(st, rc_idx)
		}
		for rc_idx in lg.rt_opaque {
			pr_mark_rt_opaque(st, rc_idx)
		}
		for rc_idx in lg.rt_hier_opaque {
			pr_mark_rt_hierarchy_opaque(st, rc_idx)
		}
		for rc_idx in lg.rt_cls_attr_read {
			pr_mark_rt_cls_attr_read(st, rc_idx)
		}
		for cid in lg.static_hier_slots {
			pr_mark_static_hierarchy_slots(st, cid)
		}
		for sym in lg.deferred_syms {
			pr_mark_deferred_sym(st, sym)
		}
		for ti in lg.slot_tmpls {
			pr_mark_tmpl_dyn(st, ti, true)
		}
		for mi in lg.mod_opaque {
			pr_mark_mod_opaque(st, mi)
		}
		for mi in lg.mod_escaped {
			pr_mark_mod_escaped(st, mi)
		}
		for ma in lg.mod_attrs {
			pr_mark_mod_attr(st, ma.cid, ma.attr)
		}
		for mi in lg.mod_init_demanded {
			pr_mark_mod_init_demanded(st, mi)
		}
		for pfx in lg.mod_prefix_opaque {
			pr_mark_mod_prefix_opaque(st, pfx)
		}
	}
}

prune_program :: proc() {
	clear(&pr_skip_stmts)

	// Pre-populate ld_in_lib_cache so parallel prune workers only perform read-only lookups.
	if source_is_combined {
		for u in source_units {
			_ = ld_in_lib(u.path)
		}
	}
	n_insts := len(ck_insts)
	n_meths := len(cmethods)
	n_classes := len(classes)
	if progress_mode != .Off && (n_insts > 0 || n_meths > 1) {
		progress_stage_update("pruning")
	}

	st := Prune_State {
		inst_live         = make([]bool, n_insts, context.temp_allocator),
		inst_scanned      = make([]bool, n_insts, context.temp_allocator),
		inst_orig_used    = make([]bool, n_insts, context.temp_allocator),
		meth_live         = make([]bool, n_meths, context.temp_allocator),
		meth_slot         = make([]bool, n_meths, context.temp_allocator),
		meth_scanned      = make([]bool, n_meths, context.temp_allocator),
		cls_live          = make([]bool, n_classes, context.temp_allocator),
		cls_escapes       = make([]bool, n_classes, context.temp_allocator),
		cls_all_slots     = make([]bool, n_classes, context.temp_allocator),
		cls_dyn_attrs     = make(map[u64]bool, 64, context.temp_allocator),
		mod_dyn_attrs     = make(map[u64]bool, 64, context.temp_allocator),
		global_dyn_attrs  = make(map[u32]bool, 128, context.temp_allocator),
		global_attr_prefixes = make(map[string]bool, 32, context.temp_allocator),
		mod_obj_of_inst   = make(map[int]int, 32, context.temp_allocator),
		mod_obj_by_mi     = make(map[int]int, 32, context.temp_allocator),
		cbody_of_inst     = make(map[int]int, 32, context.temp_allocator),
		rt_by_sym         = make(map[u32]int, 32, context.temp_allocator),
		rt_by_hidden      = make(map[u32]int, 16, context.temp_allocator),
		rt_by_prep_sym    = make(map[u32]int, 32, context.temp_allocator),
		rt_alias_stmt     = make(map[u32]int, 16, context.temp_allocator),
		rt_owner_of_inst  = make(map[int]int, 64, context.temp_allocator),
		rt_deferred_stmt  = make(map[u32]int, 64, context.temp_allocator),
		slot_tmpls_of_sym = make(map[u32][dynamic]int, 64, context.temp_allocator),
		deferred_closure_stmt = make(map[u32]u32, 64, context.temp_allocator),
		deferred_by_sym   = make(map[u32][dynamic]u32, 64, context.temp_allocator),
		deferred_by_mod   = make(map[int][dynamic]u32, 32, context.temp_allocator),
		deferred_namedtuple_syms = make(map[u32]bool, 32, context.temp_allocator),
		deferred_sym_live = make(map[u32]bool, 64, context.temp_allocator),
		deferred_sym_scanned = make(map[u32]bool, 64, context.temp_allocator),
		deferred_import_stmt = make(map[u32]int, 64, context.temp_allocator),
		deferred_import_by_mi = make(map[int][dynamic]u32, 32, context.temp_allocator),
		stmt_enclosing_init = make(map[u32]int, 128, context.temp_allocator),
		path_to_mi        = make(map[string]int, len(ld_modules) + 4, context.temp_allocator),
		mod_name_to_mi    = make(map[string]int, len(ld_modules) + 4, context.temp_allocator),
		init_inst_of_mi   = make(map[int]int, len(ld_modules) + 4, context.temp_allocator),
		mi_of_init_inst   = make(map[int]int, len(ld_modules) + 4, context.temp_allocator),
		mod_init_pure     = make([]bool, len(ld_modules), context.temp_allocator),
		mod_init_demanded = make([]bool, len(ld_modules), context.temp_allocator),
		mod_init_activated = make([]bool, len(ld_modules), context.temp_allocator),
		mod_opaque_propagated = make([]bool, len(ld_modules), context.temp_allocator),
		rc_alias_syms     = make(map[u32]bool, 8, context.temp_allocator),
		gm_alias_syms     = make(map[u32]bool, 8, context.temp_allocator),
		const_str_lists   = make(map[u32]u32, 16, context.temp_allocator),
		const_str_globals = make(map[u32]u32, 32, context.temp_allocator),
		mod_global_syms   = make(map[u32]bool, 64, context.temp_allocator),
		mod_sym_to_mi     = make(map[u32]int, 64, context.temp_allocator),
		native_opaque_syms = make(map[u32]bool, 16, context.temp_allocator),
		write_only_mod_dict = make(map[u32]bool, 16, context.temp_allocator),
		cur_rt_cls        = -1,
		cur_static_cid    = -1,
		mro_loop_rc       = -1,
		doc_id            = intern("__doc__"),
		dict_id           = intern("__dict__"),
		modules_id        = intern("modules"),
		subclasses_id     = intern("__subclasses__"),
		init_id           = intern("__init__"),
		new_id            = intern("__new__"),
		init_subclass_id  = intern("__init_subclass__"),
		abstractmethod_id = intern("abstractmethod"),
		keys_id           = intern("keys"),
		update_id         = intern("update"),
		file_kw_id        = intern("file"),
		write_id          = intern("write"),
		flush_id          = intern("flush"),
		send_id           = intern("send"),
		throw_id          = intern("throw"),
		close_id          = intern("close"),
		insert_id         = intern("insert"),
	}
	st.mod_objs.allocator = context.temp_allocator
	st.rt_classes.allocator = context.temp_allocator

	init_name_to_mi := make(map[u32]int, len(ld_modules) + 4, context.temp_allocator)
	for m, mi in ld_modules {
		if m.path != "" {
			st.path_to_mi[m.path] = mi
		}
		if m.name_text != "" {
			st.mod_name_to_mi[m.name_text] = mi
		}
		if m.shown_name != "" {
			st.mod_name_to_mi[m.shown_name] = mi
		}
		if m.dyn && m.dyn_name != 0 {
			init_name_to_mi[m.dyn_name] = mi
		}
	}
	for i in 0 ..< n_insts {
		st.inst_orig_used[i] = ck_insts[i].used
		if ck_insts[i].used {
			pr_index_rt_class(&st, i)
			if mi, ok := init_name_to_mi[nodes[ck_insts[i].node].a]; ok {
				st.init_inst_of_mi[mi] = i
				st.mi_of_init_inst[i] = mi
			}
		}
	}
	for ti in 0 ..< len(ck_tmpls) {
		tm := ck_tmpls[ti]
		if tm.slot && tm.slot_sym != 0 {
			lst := st.slot_tmpls_of_sym[tm.slot_sym]
			if lst.allocator.procedure == nil {
				lst.allocator = context.temp_allocator
			}
			append(&lst, ti)
			st.slot_tmpls_of_sym[tm.slot_sym] = lst
		}
	}

	top_stmts := list_get(nodes[module_root].a)
	pr_link_rt_class_sites(&st, top_stmts)
	pr_index_mod_objs(&st)
	st.rt_hier_marked = make([]bool, len(st.rt_classes), context.temp_allocator)
	st.static_sub_cids = make([][dynamic]int, n_classes, context.temp_allocator)
	for cid in 0 ..< n_classes {
		st.static_sub_cids[cid].allocator = context.temp_allocator
	}
	for cid in 0 ..< n_classes {
		for b in classes[cid].bases {
			if b.cid >= 0 && b.cid < n_classes {
				append(&st.static_sub_cids[b.cid], cid)
			}
		}
	}

	// Root 1: module top-level statements.
	st.cur_ret_type = TY_INVALID
	for s, si in top_stmts {
		if (si & 63) == 0 && progress_stage_due() {
			progress_stage_update("pruning")
		}
		pr_scan_stmt(&st, s)
	}

	// Fixed-point propagation across functions, static class methods, and runtime class methods.
	prune_scanned := 0
	work := make([dynamic]Prune_Work_Item, 0, 256, context.temp_allocator)
	n_workers := par_worker_count()
	for {
		st.changed = false

		// Propagate live globals()/eval/exec to `glob != 0` classes, slots, runtime classes, and deferred globals.
		if (st.live_globals_all || st.all_reflection) && !st.live_globals_propagated {
			st.live_globals_propagated = true
			for cid in 0 ..< n_classes {
				if symbols[classes[cid].sym].glob != 0 {
					pr_mark_cls_escapes(&st, cid)
				}
			}
			for ti in 0 ..< len(ck_tmpls) {
				tm := ck_tmpls[ti]
				if tm.slot && tm.slot_sym != 0 && symbols[tm.slot_sym].glob != 0 {
					pr_mark_tmpl_dyn(&st, ti, false)
				}
			}
			for i in 0 ..< len(st.rt_classes) {
				rc := st.rt_classes[i]
				if (rc.cls_sym != 0 && symbols[rc.cls_sym].glob != 0) ||
				   (rc.hidden_cls_sym != 0 && symbols[rc.hidden_cls_sym].glob != 0) {
					pr_mark_rt_used(&st, i)
				}
			}
			for gsym in st.deferred_by_sym {
				if symbols[gsym].glob != 0 {
					pr_mark_deferred_sym(&st, gsym)
				}
			}
			st.changed = true
		}

		// If `annotationlib.get_annotations` later gained an `eval_str=True` or escaping call, rescan it in full.
		if st.get_ann_eval_str && !st.get_ann_rescanned {
			st.get_ann_rescanned = true
			for ii in 0 ..< n_insts {
				if st.inst_live[ii] && pr_is_lib_get_annotations(ii) {
					st.inst_scanned[ii] = false
					st.changed = true
				}
			}
		}

		// Propagate dynamic sys.modules inspection to all pure-init module imports.
		if (st.sys_modules_dyn || st.all_mods_opaque || st.all_reflection) && !st.sys_modules_propagated {
			st.sys_modules_propagated = true
			for mi in 1 ..< len(ld_modules) {
				if st.mod_init_pure[mi] {
					pr_mark_mod_init_demanded(&st, mi)
				}
				if mo_idx, ok := st.mod_obj_by_mi[mi]; ok {
					st.mod_objs[mo_idx].escaped = true
				}
			}
			st.changed = true
		}

		// Propagate __subclasses__ / reflection / user __init_subclass__ to runtime classes.
		if st.global_dyn_attrs[st.subclasses_id] || st.all_reflection {
			for i in 0 ..< len(st.rt_classes) {
				pr_mark_rt_used(&st, i)
			}
			for gsym in st.deferred_namedtuple_syms {
				pr_mark_deferred_sym(&st, gsym)
			}
		} else {
			if st.has_custom_metaclass {
				for i in 0 ..< len(st.rt_classes) {
					if st.rt_classes[i].has_unknown_base {
						pr_mark_rt_opaque(&st, i)
						pr_mark_rt_used(&st, i)
					}
				}
			}
			for i in 0 ..< len(st.rt_classes) {
				if st.rt_classes[i].defines_init_subclass && st.inst_live[st.rt_classes[i].cbody_inst] {
					for sub in st.rt_classes[i].sub_rts {
						pr_mark_rt_used(&st, sub)
					}
				}
				if st.has_user_init_subclass && st.rt_classes[i].has_unknown_base && !st.rt_classes[i].in_lib_random {
					pr_mark_rt_used(&st, i)
				}
			}
		}

		// Scan creation statements of any deferred pure runtime class that became used.
		for i in 0 ..< len(st.rt_classes) {
			rc := &st.rt_classes[i]
			if rc.pure_prunable && rc.used && !rc.site_scanned {
				rc.site_scanned = true
				for ss in rc.site_stmts {
					enc := st.stmt_enclosing_init[ss] if (ss in st.stmt_enclosing_init) else -1
					if enc >= 0 {
						if enc_mi, has_mi := st.mi_of_init_inst[enc]; has_mi {
							pr_mark_mod_init_demanded(&st, enc_mi)
						}
					}
					if enc < 0 || st.inst_scanned[enc] {
						pr_scan_stmt(&st, ss)
					}
				}
				st.changed = true
			}
		}

		// Scan RHS of any deferred pure top-level / module-init binding whose symbol became live.
		for gsym in st.deferred_sym_live {
			if st.deferred_sym_scanned[gsym] {
				continue
			}
			st.deferred_sym_scanned[gsym] = true
			for ss in st.deferred_by_sym[gsym] {
				enc := st.stmt_enclosing_init[ss] if (ss in st.stmt_enclosing_init) else -1
				if enc >= 0 {
					if enc_mi, has_mi := st.mi_of_init_inst[enc]; has_mi {
						pr_mark_mod_init_demanded(&st, enc_mi)
					}
				}
				if enc < 0 || st.inst_scanned[enc] {
					pr_scan_stmt(&st, ss)
				}
			}
			st.changed = true
		}

		// Activate deferred pure-init module imports whose target module became demanded.
		for mi in 1 ..< len(ld_modules) {
			if !st.mod_init_demanded[mi] || st.mod_init_activated[mi] {
				continue
			}
			st.mod_init_activated[mi] = true
			for ss in st.deferred_import_by_mi[mi] {
				enc := st.stmt_enclosing_init[ss] if (ss in st.stmt_enclosing_init) else -1
				if enc >= 0 {
					if enc_mi, has_mi := st.mi_of_init_inst[enc]; has_mi {
						pr_mark_mod_init_demanded(&st, enc_mi)
					}
				}
				if enc < 0 || st.inst_scanned[enc] {
					pr_scan_stmt(&st, ss)
				}
			}
			st.changed = true
		}

		// Propagate dynamic attribute accesses / module reflection to deferred `__canopy_getmod_N` exports.
		for mo_idx in 0 ..< len(st.mod_objs) {
			mo := &st.mod_objs[mo_idx]
			if !st.inst_live[mo.inst_idx] {
				continue
			}
			if mo.mod_idx > 0 && mo.mod_idx < len(st.mod_init_demanded) {
				pr_mark_mod_init_demanded(&st, mo.mod_idx)
			}
			keep_all := st.all_mods_opaque || st.all_reflection || (st.computed_read_refl && mo.escaped) || mo.opaque
			if keep_all && mo.mod_idx >= 0 && mo.mod_idx < len(st.mod_opaque_propagated) && !st.mod_opaque_propagated[mo.mod_idx] {
				st.mod_opaque_propagated[mo.mod_idx] = true
				for gsym in st.deferred_by_mod[mo.mod_idx] {
					pr_mark_deferred_sym(&st, gsym)
				}
				st.changed = true
			}
			mo_stmts := list_get(nodes[mo.if_node].b)
			for e_idx in 0 ..< len(mo.entries) {
				e := &mo.entries[e_idx]
				if e.live {
					continue
				}
				if keep_all || st.mod_dyn_attrs[ck_ckey(mo.mod_idx, e.key_name)] ||
				   (mo.escaped && (st.global_dyn_attrs[e.key_name] || pr_matches_global_prefix(&st, e.key_name))) {
					e.live = true
					pr_scan_stmt(&st, mo_stmts[e.stmt_idx])
					st.changed = true
				}
			}
		}

		// Propagate global_dyn_attrs, all_reflection, and dunders to static class methods.
		for mi in 1 ..< n_meths {
			if st.meth_slot[mi] {
				continue
			}
			cm := cmethods[mi]
			cid := int(cm.cls)
			need := false
			if st.cls_all_slots[cid] || ((st.all_reflection || st.computed_read_refl) && st.cls_escapes[cid]) {
				need = true
			} else if st.cls_dyn_attrs[ck_ckey(cid, cm.name)] {
				need = true
			} else if st.cls_escapes[cid] && (st.global_dyn_attrs[cm.name] || pr_is_implicit_dunder(cm.name) || pr_matches_global_prefix(&st, cm.name)) {
				need = true
			}
			if need {
				pr_mark_meth_slot(&st, u32(mi))
			}
		}

		// Propagate live attribute names, dunders, and reflection to runtime class methods.
		for rc_idx in 0 ..< len(st.rt_classes) {
			rc := &st.rt_classes[rc_idx]
			if !st.inst_live[rc.cbody_inst] {
				continue
			}
			keep_all := rc.opaque || st.all_reflection || (st.computed_read_refl && rc.used) || (st.has_custom_metaclass && rc.has_unknown_base)
			for m_idx in 0 ..< len(rc.methods) {
				m := &rc.methods[m_idx]
				if m.live {
					continue
				}
				if keep_all || (m.doc_trigger && ((rc.used && st.doc_attr_read) || rc.has_cls_attr_read)) ||
				   (!m.doc_trigger && rc.used && (st.global_dyn_attrs[m.key_name] || m.is_dunder || pr_matches_global_prefix(&st, m.key_name))) ||
				   (!m.doc_trigger && rc.has_bases && (st.global_dyn_attrs[m.key_name] || pr_matches_global_prefix(&st, m.key_name))) {
					m.live = true
					pr_mark_inst(&st, m.target_inst)
					// Scan closure capture/default args now that this method is live.
					cbody_stmts := list_get(nodes[ck_insts[rc.cbody_inst].node].c)
					if m.stmt_idx >= 0 && m.stmt_idx < len(cbody_stmts) {
						pr_scan_stmt(&st, cbody_stmts[m.stmt_idx])
					}
					if m.store_idx >= 0 && m.store_idx < len(cbody_stmts) {
						pr_scan_stmt(&st, cbody_stmts[m.store_idx])
					}
					if m.key_name == st.init_subclass_id && !pr_is_lib_random_init_subclass(nodes[ck_insts[m.target_inst].node].pos) {
						rc.defines_init_subclass = true
						if !st.has_user_init_subclass {
							st.has_user_init_subclass = true
							st.changed = true
						}
					}
					st.changed = true
				} else if !m.prop_stub && st.computed_set_refl && rc.used && m.is_property && m.store_idx >= 0 {
					m.prop_stub = true
					cbody_stmts := list_get(nodes[ck_insts[rc.cbody_inst].node].c)
					if m.store_idx < len(cbody_stmts) {
						rhs_call := nodes[cbody_stmts[m.store_idx]].b
						// Only keep the property constructor callee (e.g. `enum.property`), not the dead getter `fget`.
						if nodes[rhs_call].builtin == .None {
							pr_scan_expr(&st, nodes[rhs_call].a, false)
						}
					}
					st.changed = true
				}
			}
		}

		// Collect newly live static class methods and function instances for this round.
		clear(&work)
		for mi in 1 ..< n_meths {
			if !st.meth_live[mi] || st.meth_scanned[mi] {
				continue
			}
			st.meth_scanned[mi] = true
			append(&work, Prune_Work_Item{is_meth = true, idx = mi})
			st.changed = true
		}

		for ii in 0 ..< n_insts {
			if !st.inst_live[ii] || st.inst_scanned[ii] {
				continue
			}
			st.inst_scanned[ii] = true
			append(&work, Prune_Work_Item{is_meth = false, idx = ii})
			st.changed = true
		}

		if len(work) > 0 {
			prune_scanned += len(work)
			if progress_stage_due() {
				progress_stage_update("pruning (%d scanned)", prune_scanned)
			}
			if len(work) < 64 || n_workers <= 1 {
				for item in work {
					pr_scan_one_item(&st, item)
				}
			} else {
				logs := make([]Prune_Log, n_workers, context.temp_allocator)
				rctx := Prune_Round_Ctx {
					base_st = &st,
					work    = work[:],
					logs    = logs,
				}
				par_for(len(work), 64, 16, .Stage, &rctx, pr_round_worker)
				pr_merge_logs(&st, logs)
				par_reset_stage()
			}
		}

		if !st.changed {
			break
		}
	}

	// Commit static class method pruning results.
	for mi in 1 ..< n_meths {
		cmethods[mi].live = st.meth_live[mi]
		cmethods[mi].needs_slot = st.meth_slot[mi]
	}

	// Rewrite pruned runtime class body functions before dropping unreachable instances.
	pr_apply_rt_pruning(&st)
	pr_apply_mod_obj_pruning(&st)

	// Record pruned pure-init statements, pure runtime class creations, and pure imports in `pr_skip_stmts`.
	for i in 0 ..< len(st.rt_classes) {
		rc := st.rt_classes[i]
		if rc.pure_prunable && !rc.used {
			for ss in rc.site_stmts {
				pr_skip_stmts[ss] = true
			}
		}
	}
	for ss, gsym in st.deferred_closure_stmt {
		if !st.deferred_sym_live[gsym] {
			pr_skip_stmts[ss] = true
		}
	}
	for ss, mi_b in st.deferred_import_stmt {
		if !st.mod_init_demanded[mi_b] {
			pr_skip_stmts[ss] = true
		}
	}

	// Commit function/thunk instance pruning results.
	for ii in 0 ..< n_insts {
		if st.inst_orig_used[ii] && !st.inst_live[ii] {
			ck_insts[ii].used = false
		}
	}

	free_all(context.temp_allocator)
}
