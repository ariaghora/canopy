# canopy design

canopy is an ahead-of-time Python-to-C11 compiler written in Odin targeting CPython 3.15 semantics.
It runs a parallel Odin compiler pipeline (wave-based parallel lex/parse, parallel pruning and
integer-range analysis, parallel deterministic C emission, bucketed parallel C splitting, parallel
SHA-256 object-cache I/O, and longest-first parallel C compilation), emits per-module ISO C11
translation units, links against a cached modular runtime of 62 standalone plain-C11 translation
units (including 41 `rt_core_*.c` native stdlib core units such as `rt_core_sre.c`, `rt_core_types.c`,
`rt_core_codecs.c`, `rt_core_cmath.c`, `rt_core_contextvars.c`, `rt_core__typing.c`, `rt_core_ast.c`,
`rt_core_ctypes.c`, `rt_core_array.c`, `rt_core_socket.c`, and `rt_core_binascii.c`, backing 40
native modules in `src/native.odin` alongside `sys` and `math`, `rt_complex.c` for `complex`,
`rt_tstr.c` for PEP 750 t-strings, plus the opt-in `rt_core_eval.c` dynamic evaluator unit), uses
8-byte NaN-boxed `rt_val` values with decoupled 64-bit `rt_pint` slots, V8/PyPy-style Hidden Classes
(`rt_shape` / `rt_shape_bag`), 128-byte shape-guarded 4-way polymorphic inline caches (`rt_ic.inc`),
and a plain-C11 hybrid generational mark-sweep garbage collector (`runtime/rt_gc.c` +
`runtime/rt_gc_{alloc,mark,sweep}.inc`) with dirty static root tracking, and dead-strips unused
runtime code at link time. This document is both the design record and the contract between the
stages (lexer, parser, checker, emitter, module loader, build driver, runtime). `src/common.odin`
holds the shared data definitions.

**Correctness rule.** For every accepted program the binary has the same stdout and exit code as
`python3`. If that cannot be guaranteed the compiler rejects the program with
`file:line:col: error: message` (line, col 1-based). Rejecting is always fine; a silent difference is a bug.
The first error aborts the compilation (`fatal` in `common.odin`), exit code 1.

## Pipeline and files

| stage | file | public entry |
|---|---|---|
| lexer | `src/lexer.odin` | `lex(src: []byte) -> #soa[dynamic]Token` |
| parser | `src/parser.odin` | `parse()` reads `source`, `tokens`; fills `nodes`, `extra`, `module_root` |
| checker | `src/checker.odin` | `check()` annotates the AST, fills `symbols`, `types` |
| emitter | `src/emitter.odin` | `emit_c() -> string` (text lives in `c_arena`) |
| driver | `src/main.odin` | `main` |

Shared: `src/common.odin` (arenas, interning, token/node/type/symbol definitions, `fatal`),
`src/debug.odin` (`dump_ast`, behind `--dump-ast`), `src/modules_load.odin` / `src/native.odin` (module
loader and native stdlib core descriptors), `src/ext_probe.odin` (lazy cached host C-library probing for
on-demand external cores), `src/pybridge.odin` (opt-in `--pybridge` `libpython` discovery and star-export
inspection), `src/parallel.odin` / `src/frontend_par.odin` / `src/prune.odin` / `src/intrange.odin` /
`src/emit_par.odin` (lazy worker pool and parallel frontend, pruning, integer-range analysis, and C emission),
and `src/split.odin` / `src/cbuild.odin` / `src/cache.odin` (bucketed parallel per-module C splitting, LPT
parallel C compilation, and indexed object cache) — 60 Odin files in `src/`. Runtime: `runtime/rt.h`,
`runtime/rt_internal.h`, 63 core split `runtime/rt_*.c`/`.inc` translation units (`RT_UNITS` in
`src/cache.odin`, comprising 21 core runtime TUs and 42 core `rt_core_*.c` units), 7 on-demand
external-library `rt_core_*.c` units (`EXT_RT_UNITS`, bringing `rt_core_*.c` to 49), 1 opt-in
`runtime/rt_pybridge.c` unit (`--pybridge`), and the single-TU amalgamation `runtime/rt.c` (72 `runtime/*.c`
files total; 953 exported core runtime symbols, or 961 with all 7 external units).
Helper procedures inside a stage's file are fine; each stage has exactly one entry point other files call.

Build: `odin build src -out:canopy -o:speed -vet -strict-style` (output `./canopy` at the repository root).

Command line: `canopy file.py [-o out]` | `--emit-c out.c` | `--dump-tokens` | `--dump-ast` |
`--cc <path>` (default `cc`) | `--path <dir>` (repeatable) | `--pybridge` | `--pybridge-python <path>` |
`-w` | `-Werror` | `-Wmixed` | `--progress` | `--no-progress` | `--no-split` | `--no-strip` |
`--lib-notes`. The executable is self-contained: the whole `runtime/` folder (`rt.c`, `rt.h`, every
`rt_*.inc`, `unicode_tables.h`, ...) is compiled into it by `#load_directory("../runtime")` in `src/main.odin`, so every file in that
folder is picked up by the next `odin build` and a missing folder is a build error. For `-o`, the driver creates a private
temporary directory per run (`canopy-XXXXXXXXXX` under `$TMPDIR` or `/tmp`, so concurrent runs never share files), writes the
generated C and the embedded runtime into it, then builds the program from one C file per Python module and the split runtime archive `libcanopy_rt.a` (the paragraphs after this one); with `--no-split`, or when the C text cannot be split, it compiles `gen.c` to `program.o`, compiles/reuses the 63 core split runtime objects (plus only imported `EXT_RT_UNITS` and, under `--pybridge`, `rt_pybridge.o`) archived into `libcanopy_rt.a`, and links with dead-stripping and default symbol stripping (`--no-strip` keeps symbols). It removes the directory
whether the C compiler succeeds or fails (not when canopy is killed by a signal). `$CANOPY_RUNTIME` is an optional override:
when set, the driver compiles that on-disk runtime directory instead of the embedded copy (for runtime development, so edits
need no `odin build`). A `runtime/` folder next to the executable is deliberately never used: it could silently differ from the
runtime the executable was built with. After changing `runtime/`, rebuild canopy so the embedded copy is current.

**Object cache** (`src/cache.odin`, `src/ext_probe.odin`, `runtime_objects` in `src/main.odin`, `build_split` in `src/cbuild.odin`). The generated C includes only `rt.h`, and the runtime is split into 63 always-available standalone plain-ISO-C11 translation units (`RT_UNITS` in `src/cache.odin`), 7 on-demand external-library units (`EXT_RT_UNITS`), and 1 opt-in `--pybridge` unit (`PYBRIDGE_RT_UNIT` in `src/pybridge.odin`), so every runtime subsystem object and every Python module object is compiled in parallel and cached individually as `rt-<key>-<sha256 of the object>.o` and `tu-<key>-<sha256 of the object>.o` in `$CANOPY_CACHE_DIR`, else in the user cache folder plus `canopy` (macOS `~/Library/Caches/canopy`, Linux `$XDG_CACHE_HOME/canopy` or `~/.cache/canopy`). A compiler fingerprint (`cc_fingerprint`) hashes the C compiler's resolved path, size, modification time, `--version`, `-dumpmachine`, and compiler environment variables (`RT_CC_ENV`: `SDKROOT`, `CPATH`, ...). Each runtime unit key (`rt_unit_cache_key_with_headers`) hashes `RT_CACHE_FORMAT` (`"canopy-object-4"`), `"rt"`, unit name, compiler fingerprint, `RT_CC_FLAGS` (`-std=c11 -O2 -c` on macOS/Windows, adding `-ffunction-sections -fdata-sections` on Linux/ELF), pre-read `rt.h` and `rt_internal.h`, and that unit's own `.c`/`.inc`/`.h` dependencies (read from the embedded table or from `$CANOPY_RUNTIME` on disk, so editing one subsystem recompiles only that one unit); external units also fold in their discovered compiler/library flags, and `rt_pybridge` folds in the target Python `sysconfig` fingerprint. Each module key (`tu_cache_key_init`/`tu_cache_key_finish`) clones a pre-hashed SHA-256 prefix over `RT_CACHE_FORMAT`, `"tu"`, compiler fingerprint, `RT_CC_FLAGS`, and `rt.h`, then hashes the module's C text. `cache_index_build` indexes the cache directory once into an O(1) `Cache_Index` hash map keyed by `<kind>-<key>`, and `rt_prep_worker`/`tu_prep_worker` run SHA-256 key hashing, thread-safe `cache_lookup_indexed` verification, and `.o`/`.c` file I/O across the worker pool in parallel. A lookup checks the file against the SHA-256 in its name, deleting and recompiling any corrupt entry; a missing or unwritable cache folder falls back silently to compiling. Positive host C-library probes are cached alongside objects as `ext-<key>.probe` (`EXT_PROBE_FORMAT = "ext-probe-1"`). After compilation, `cache_store_batch` hashes and atomically renames newly compiled `.o` files into the cache in parallel (distinct temp salts per job) and calls `cache_prune` once, keeping the 256 newest `rt-*.o` entries, 2048 newest `tu-*.o` entries, and 256 newest `ext-*.probe` entries (`RT_CACHE_KEEP`, `TU_CACHE_KEEP`, `EXT_PROBE_CACHE_KEEP`). The system headers and libraries the compiler reads are not in the object key (docs/GAPS.md).

**Linker dead-stripping, symbol stripping, and modular split runtime** (`src/main.odin`, `src/cbuild.odin`, `runtime/rt_internal.h`, `runtime/rt_*.c`, `runtime/rt.c`). Both split and `--no-split` builds pack the 63 core runtime `.o` objects (plus only active `EXT_RT_UNITS` and, when `--pybridge` is passed, `rt_pybridge.o`) into a static archive (`ar rcs libcanopy_rt.a`) and link with platform dead-stripping (`-Wl,-dead_strip` on macOS; `-ffunction-sections -fdata-sections` + `-Wl,--gc-sections` and `-Wl,--start-group libcanopy_rt.a -Wl,--end-group` on Linux/ELF). Debug and symbol tables are stripped by default (`-Wl,-S -Wl,-x` plus post-link `strip` on macOS, preserving arm64 ad-hoc signing; `-Wl,-s` on Linux/ELF); `--no-strip` disables stripping for debugging. This keeps a stripped `print(1)` binary at ~52 KB on macOS arm64 (linking `libSystem.B.dylib` only) and ~69 KB on Linux aarch64 (linking `libm.so.6` and `libc.so.6` only). The core runtime is organized into focused units—`rt_base.c`, `rt_gc.c` (`rt_gc_alloc.inc`, `rt_gc_mark.inc`, `rt_gc_sweep.inc`), `rt_str.c`, `rt_cont.c`, `rt_val.c`, `rt_meth.c` (`rt_dunder.inc`, `rt_meth.inc`), `rt_obj.c` (`rt_attrnames.inc`, `rt_name_cls.inc`, `rt_shape.inc`, `rt_inst.inc`, `rt_call.inc`, `rt_ic.inc`, `rt_sig.inc`, `rt_descr.inc`, `rt_suggest.inc` + `rt_dirnames.inc`), `rt_cls.c`, `rt_exc.c`, `rt_iterfn.c`, `rt_math.c`, and `rt_core.c`—while heavy read-only tables (`unicode_tables.h` in `rt_unicode.c`, `codec_tables.h` in `rt_codecs.c`, `opcode_tables.h` in `rt_core_opcode.c`, `unicodedata_tables.h` in `rt_core_unicodedata.c`) and optional subsystems (`rt_big.c`, `rt_bytes.c`, `rt_complex.c`, `rt_set.c`, `rt_fmt.c`, `rt_gen.c`, `rt_tstr.c`, the 42 core `rt_core_*.c` units + 7 on-demand `EXT_RT_UNITS` `rt_core_*.c` units backing all 48 `NATIVE_MODULES` entries plus `sys`, `GenericAlias`, and the opt-in `rt_core_eval.c` dynamic evaluator unit, and the opt-in `rt_pybridge.c` bridge) are decoupled using plain standard C11 function-pointer hooks (zero compiler extensions): `rt_throw_hook`, `rt_attr_err_suffix_hook`, `rt_io_*_hook`, `rt_eval_val_hook`/`rt_exec_val_hook`/`rt_compile_val_hook`, `rt_atexit_run_hook`, `rt_gc_shutdown_hook`, `rt_big_to_str_hook`, `rt_abc_check_abstract_hook`, `rt_bytes_ops`, `rt_complex_ops`, `rt_set_ops`, `rt_cls_ops`, `rt_pybridge_ops`, dynamic `rt_native_register()` (emitter calls `rt_reg_mod_<mod>()` only for imported native cores and `rt_reg_mod__eval()` only when `eval`/`exec`/`compile` is reachable), lazy `rt_get_argv()`, and the `RT_CLS_BUILTIN` flag bit on `rt_class.ready`. `runtime/rt.c` remains as a thin `#include` amalgamation of the 63 core `rt_*.c` units (with `#ifdef CANOPY_WITH_*` guards for the 7 external units and `rt_pybridge.c`) so single-TU consumers (`--emit-c`, `tests/*_driver.c`) continue to work identically.

**Parallel Odin compiler pipeline** (`src/parallel.odin`, `src/frontend_par.odin`, `src/prune.odin`, `src/intrange.odin`, `src/emit_par.odin`, `src/split.odin`, `src/cbuild.odin`). Multi-module builds parallelize across CPU cores while preserving byte-for-byte deterministic output and zero thread startup cost on small/single-file builds:

* **Lazy worker pool (`src/parallel.odin`):** `par_pool` (`PAR_MAX_WORKERS = 64`) creates OS threads and per-worker arenas lazily on the first `par_for` whose item count meets `min_parallel`. The main thread participates as worker 0 (`n_workers - 1` background threads), each worker owns three private lock-free `.Single_Thread` virtual arenas (`persist`, `stage`, `scratch`), and chunks are claimed via atomic index increments (`job_next`) for dynamic load balancing.
* **Wave-based parallel lexing and parsing (`src/frontend_par.odin`):** `ld_prefetch_waves` extracts statically reachable imports from the main file's AST and dispatches each discovered wave of Python modules in parallel (`par_for`, `min_parallel = 2`) into per-file local buffers (`Par_Parsed_File`), then merges parsed modules into the shared AST/intern tables in deterministic import order.
* **Parallel reachability pruning & integer-range analysis (`src/prune.odin`, `src/intrange.odin`):** `prune_program` runs reachability rounds across `pr_round_worker` (`min_parallel = 64`), collecting per-worker `Prune_Log` deltas merged deterministically at the round barrier. `ir_analyze` runs round-parallel Pass 1 return-range inference over int-returning functions (`>= 64` instances) and parallel Pass 2 range recording over disjoint function and method AST subtrees (`>= 64` functions/methods).
* **Parallel deterministic C emission (`src/emit_par.odin`):** `em_emit_bodies_and_thunks` dispatches function bodies, function thunks, class method bodies, and class method thunks in parallel (`>= 32` items). Workers emit into private buffers using unambiguous `\x01<tag><local_idx>\x02` sentinels for shared global tables (`canopy_nm[]`, `canopy_sbox[]`, `canopy_aic[]`, `canopy_sic[]`, `canopy_cic[]`); the main thread assigns global indices in exact sequential item order (byte-for-byte identical to sequential emission), workers patch placeholders in parallel, and the main thread concatenates all chunks into `em_out`.
* **Bucketed parallel C splitting & LPT `cc` scheduling (`src/split.odin`, `src/cbuild.odin`):** `split_program` buckets top-level items by module owner in one pass, extracts declaration identifier mentions in parallel (`split_mentions_worker`, `>= 256` declarations), builds per-module C files in parallel (`split_units_worker`, `>= 4` modules), and uses `split_non_main_untagged` to avoid dropping non-main untagged symbols so Lib/third-party modules compile with zero retries in normal builds. `run_cc_jobs` dispatches cache-miss `cc` processes in Longest-Processing-Time (LPT) descending C-source-size order (tie-breaking by index for determinism) across up to `os.get_processor_core_count()` processes, polling completions non-blockingly via `cc_job_poll(..., timeout = 0)` (`WNOHANG`) with a 2 ms backoff when no job finished.

**One C file per Python module** (`src/split.odin`, `src/emit_init.odin`, `src/cbuild.odin`, `src/cbuild_retry.odin`, `src/module_tags.odin`). `emit_c` still writes the whole program as one C text, and `--emit-c` writes exactly that one file (it is what the test harness compiles). The module-level code is not one long `main`: it is written as functions `canopy_m<T>_init_<K>` of the module with tag T and `main` calls them in order. `split_program` cuts the text into its top-level items, buckets them by module owner (`__canopy_m<T>_`; no tag means the main file, module 0), and assembles each module's file in parallel. Each file starts with `rt.h` and then holds the struct definitions, prototypes and `extern` declarations of the whole program that it mentions, directly or through others, and then its own definitions; the `static` of every function and variable is dropped. A file of another module than the main file leaves out the declarations of the main file's own `py_` names (a Lib function's local `p` is `py_p`, which would otherwise pull in a global `p` of the user's program), while `split_non_main_untagged` keeps any untagged symbols belonging to non-main modules so normal builds succeed on the first pass with zero retries; if the C compiler still refuses a module, `build_split_retry` compiles the modules again with every declaration they mention (`Split_Unit.full_text`; `CANOPY_SPLIT_STRICT=2` makes that second attempt an error). Where an item goes cannot change what the program does, and the key of an object is the hash of exactly the text that is compiled, so an object is only reused for a byte-identical C file. What the text of a module depends on is kept to the module itself: the tag T is a hash of the module's name (the next free number when two modules of one program hash alike), the counters of hidden names (`__canopy_fn<N>`, `__canopy_cb<N>`, `__genexpr_<N>`, ...) restart at 0 for every file that is parsed (`parse_counters_reset`), and the names of the lambdas and comprehension variables of a module come from the position inside its own file. What still changes the text of a module is the whole-program part: the instances made for the argument types of the callers (`py_f__1`), and the split of the module's start-up into `canopy_m<T>_init_<K>` pieces when the body of another module runs in between. A text with a shape the splitter does not know (a typedef, a preprocessor line other than `#include`, `#pragma`, `#define`, `#undef`, a declaration over several lines) is not split. `build_split` takes the split runtime objects (packed into `libcanopy_rt.a`) and each module's object from the indexed cache in parallel, compiles the misses in LPT order (one C compiler process per core, non-blocking `WNOHANG` polling, output of each kept in a log and shown afterwards), and links with platform dead-stripping and default symbol stripping (`--no-strip` disables stripping). If any compile or the link fails, the driver builds the program as one file, as before; `$CANOPY_SPLIT_STRICT` makes that an error instead, for tests (`CANOPY_TEST_SPLIT=1 python3 tests/run_tests.py` builds every program of the harness this way under `-pedantic-errors -Wall -Wextra -Werror`).

**Build progress** (`src/progress.odin`, `src/cbuild.odin`, `src/termsize_{darwin,linux,other}.odin`). It goes to stderr only. When stderr is a terminal, canopy shows one self-overwriting line while it parses the Python files (the count is "found so far", the total is known when the last import has been found) and while it checks and emits C, and a drawn bar while the modules' C is compiled (`[#######.............] 7/10 Lib/random.py  (4 from cache)  0.3 s`: units done of the total, the module being worked on, how many came from the cache, the time of the C step; it is redrawn when a unit finishes and every 0.1 s). A unit is a module; when runtime units have to be compiled they are added to the count, so the bar is never full before the C step is done, and with the runtime cached the count is the modules only. The bar fits the terminal's width (read with `ioctl` from stderr, else `$COLUMNS`, else 80): it shrinks first, then the cache count and the time go, and the module name is cut from its left, so the line never wraps. The kept lines are the runtime object, a summary that counts modules and runtime separately (`C: 10 modules (5 compiled, 5 from cache), runtime from cache, 0.3 s`) and the link. When stderr is not a terminal it writes nothing extra. `--no-progress` turns it off; `--progress` prints the same events as plain lines, one per module, terminal or not; `-w` does not change it. Every other write to stderr (error, warning, note) erases a live line first (`progress_clear`). The notes about imports inside functions of CPython Lib files that canopy cannot compile (`ImportError` when run) are collected while the files load and written as one line (`8 imports inside CPython Lib functions raise ImportError if run (annotationlib, warnings, ...); --lib-notes lists them`); `--lib-notes` writes each of them (`src/lib_notes.odin`).

## Memory

* No individual `free` or `delete` anywhere in the compiler.
* `context.allocator` is the **whole-run growing arena** (`whole_arena`): source text, interned strings,
  types, symbols, the intern map. Never freed.
* The **token array**, the **AST node array** (`nodes`) and the **AST list array** (`extra`) are each alone in
  their own *static* virtual arena with a 4 GiB reservation (`token_arena`, `node_arena`, `extra_arena`).
  They grow in place and never move (`ast_verify_stable` asserts it for nodes/extra). Because nothing
  else is allocated in those arenas, `append` resizes in place. The lexer reserves the token capacity up
  front (the number of tokens is bounded by a small multiple of the source length) so the `#soa` layout
  never has to be re-laid-out.
* Scratch data for one function or one pass uses `context.temp_allocator`, with
  `free_all(context.temp_allocator)` after each function / statement / pass.
* The generated C text is built in `c_arena` (growing) and the arena is destroyed after the file is written.

## Tokens

`#soa[dynamic]Token`, `Token{kind, start, len}` (`u8`, `u32`, `u32`). No per-token allocation. Kinds are
CPython `tokenize` kinds: `Name, Number, String, Op, Newline, Indent, Dedent, Endmarker`. No NL, no COMMENT.
Offsets: `Indent` covers the indentation whitespace; `Dedent` has length 0 and the offset of the first token of the
line that caused it (at end of input: offset `len(source)`); `Newline` covers the newline characters (`\n` or
`\r\n`; length 0 at end of input without a trailing newline); `Endmarker` has length 0 at offset `len(source)`.
Keywords are `Name` tokens (the parser interns the text and compares against `Name_Id`).
`--dump-tokens` prints `<KIND> <line>:<col> <json text>` per token (line 1-based, col the 0-based byte column).

## Interning

`intern(string) -> u32` is one table for identifiers and string constants. The first ids are the
`Name_Id` enum (keywords, builtin names, `sep`, `end`, `__name__`, `__main__`); id 0 is the empty string.
After lexing the compiler compares names by id.

## AST

`Node` is 32 bytes: `kind, op, builtin, flags, type, pos, a, b, c, d, e`. `pos` is the byte offset of the node's first token.
`nodes[0]` is the invalid node (all zero). A **list ref** is an index into `extra`: `extra[ref] = n`, followed by n words;
ref 0 is the empty list (`list_add`, `list_get`). `Type_Id`, symbol ids, interned ids are all `u32`.
All child fields are node indices unless marked otherwise. `0` in an optional child means "absent".

| kind | fields |
|---|---|
| `Int_Lit` | value: low 32 bits in `a`, high 32 bits in `b` (an i64; `node_i64`) |
| `Float_Lit` | f64 bits in `a`,`b` (`node_f64`) |
| `Str_Lit` | `a` = interned decoded value |
| `Bool_Lit` | `a` = 0 or 1 |
| `None_Lit` | |
| `Name` | `a` = interned name; `b` = symbol id (checker) |
| `Unary` | `op` = Neg/Pos/Not/Invert; `a` = operand |
| `Binary` | `op` = Add/Sub/Mul/Div/Floor_Div/Mod/Pow/Shl/Shr/Bit_And/Bit_Or/Bit_Xor; `a` = lhs, `b` = rhs |
| `Bool_Op` | `op` = And/Or; `a` = lhs, `b` = rhs (left-associative nesting) |
| `Compare` | `a` = first operand; `b` = list ref of `2n` words `op0, rhs0, op1, rhs1, ...` (`op` as `u32(Op)`: Eq/Ne/Lt/Le/Gt/Ge/In/Not_In/Is/Is_Not, rhs node index) |
| `If_Exp` | `a` = condition, `b` = value if true, `c` = value if false |
| `Walrus` | `(name := value)`: `a` = the target `Name` node, `b` = the value; the value of the expression is the variable after the store (`src/walrus.odin`) |
| `Call` | `a` = callee (a `Name` node); `b` = list ref of positional argument nodes; `c` = list ref of `2m` words `name0, value0, ...` (keyword arguments: interned name, node); `builtin` set by the checker |
| `Module` | `a` = list ref of statements (the root, `module_root`) |
| `Expr_Stmt` | `a` = expression |
| `Assign` | `a` = first target (`Name`), `b` = value, `c` = list ref of further targets (`Name`s) of a chained assignment `a = b = v` (0 if none): the value is evaluated once, then assigned to `a`, then to the `c` targets in order |
| `Ann_Assign` | `a` = target (`Name`), `b` = annotation (`Name` or `None_Lit`), `c` = value or 0 |
| `Aug_Assign` | `op` = Add/Sub/Mul/Div/Floor_Div/Mod/Pow/Shl/Shr/Bit_And/Bit_Or/Bit_Xor; `a` = target (`Name`), `b` = value; `type` = type of the binary result (checker) |
| `If` | `a` = condition, `b` = body list ref, `c` = else list ref (an `elif` is an else list holding one `If`) |
| `While` | `a` = condition, `b` = body list ref |
| `For` | `a` = target (`Name`), `b` = iterable (a `Call` of `range`), `c` = body list ref |
| `Break`, `Continue`, `Pass` | |
| `Return` | `a` = value or 0 |
| `Assert` | `a` = test, `b` = message or 0 |
| `Func_Def` | `a` = interned name; `b` = list ref of `3n` words `name, annotation node, symbol id` per parameter (symbol id 0 until the checker fills it); `c` = body list ref; `d` = return annotation node (0 if missing); `e` = symbol id (checker); `type` = the Func type (checker) |

Flags: `.Cond` is set by the checker on an expression whose value is only used for its truth (see Checker).
The parser folds a unary minus applied directly to an integer literal into a negative literal (so
`-9223372036854775808` works); a literal that does not fit in 64 bits is `Int_Lit` with `Node_Flag.Big_Lit` (its `c` is the decimal text,
`a`/`b` hold the value clamped to int64; see "Big ints"), and one of more than 4300 digits is a compile error, as in CPython.

## Types

`Type_Id` indexes `types`. Fixed ids: `TY_INVALID 0, TY_NONE 1, TY_BOOL 2, TY_INT 3, TY_FLOAT 4, TY_STR 5`.
A `Type` is `{kind, a, b}`; a function type has `a` = return type and `b` = list ref of parameter types
(created with `type_func`). A later milestone can add compound types and further tags to `Num` as new kinds
without changing existing entries. Every expression node has `type` set by the checker.

## Symbols

`symbols[0]` is invalid. `Symbol{name, kind, builtin, type, func, node}`. Kinds: `Builtin` (pre-created for
print, len, abs, min, max, int, float, str, bool, range), `Func` (module-level def), `Global` (module-level
variable), `Local`, `Param` (`func` = owning `Func_Def` node). A `Name` expression node points at its
symbol through `b`.

## Names in the generated C

Every Python identifier `x` (function, global, local, parameter) becomes `py_x`. Compiler temporaries are `t<N>`
(numbered per C function). Everything from the runtime starts with `rt_` / `RT_`. The three prefixes cannot clash
with each other or with C keywords, and a Python name `t1` becomes `py_t1`, never `t1`.
C types: `int` -> `rt_pint` (an `rt_val` whose tag is `RT_T_INT` or `RT_T_BIG`, see "Big ints"; `rt_int` is the int64_t inside), `float` -> `rt_float` (double), `bool` -> `rt_bool` (bool),
`str` -> `rt_str` (`{const char *p; int64_t len;}`, UTF-8, not NUL terminated), `None` -> `rt_none`
(a small integer; value `RT_NONE`; a function returning `None` is a C `void` function).
The file starts with `#include "rt.h"`, then prototypes of all functions, then module-level variables, then
the functions, then `int main(void)` with the module-level statements between `rt_init();` and `rt_finish();`.

## Semantic rules every stage relies on

These decide what the checker must reject and what the emitter must generate. Every one of them was
checked against `python3` unless it says otherwise.

### Typing

* Static types only: `int float bool str None`. Annotated names get their declared type; unannotated
  locals/globals get the type of their first assignment; the type of a name never changes.
* **No implicit conversions between types anywhere** (assignment, argument passing, `return`, `+=`), with one
  decided exception (see "Float slots holding an int or bool" below): an `int` or `bool` value may be stored where
  `float` is declared and a `bool` where `int` is declared (`f: float = 1`, `i: int = True`, `g(2)` for a `float` parameter,
  `return True` from `-> int`); CPython keeps the object as it is (an int stays an int, a bool stays a bool), and so does canopy.
  A `float` where `int` or `bool` is expected, an `int` where `bool` is expected, and a change of type of an *inferred* (not
  declared) variable stay rejected.

### Float slots holding an int (decision: tagged number)

Type `Num` (`TY_NUM`, C type `rt_num`) is the *value type* of a slot declared `float` into which an int can flow. It is the first
piece of the tagged runtime value, which is reserved for values whose type cannot be worked out at compile time (see "Untyped parameters:
planned design" at the end of this document): `typedef struct { uint8_t tag; union { rt_int i; rt_float f; } v; } rt_num;`
with `RT_NUM_INT 0`, `RT_NUM_FLOAT 1` (later tags: bool, str, none, ...). The checker assigns `Num` to a declared-`float` variable,
parameter or return only when an int-typed (or `Num`-typed) expression can reach it; when every value stored there is provably a float
(float literal, `float(...)`, `/`, float arithmetic) the slot stays plain `rt_float`. Anything of type `Num` is dispatched by tag at runtime:
`+ - * //  % **` (int result stays int with overflow check, any float operand gives float, `/` gives float), comparisons (exact int/float rules),
`print`, `str()`, `int()`, `float()`, `bool()`, `abs`, `min`, `max`, unary `-`, truthiness. The result type of an operation involving a `Num` is `Num`
(`/` and `float()` give `float`; `int()` gives `int`; comparisons `bool`). Runtime functions: `rt_num_int(i)`, `rt_num_float(f)`, `rt_num_add/sub/mul/truediv/floordiv/mod/pow/neg/abs`,
`rt_num_cmp` (-1/0/1/2), `rt_num_to_str`, `rt_write_num`, `rt_num_to_int`, `rt_num_to_float`, `rt_num_truthy`. Mixed `Num` with `int`/`float`/`bool` operands
are promoted with `rt_num_int`/`rt_num_float` first. `**` with a `Num` base keeps the same exponent restrictions (the exponent must be provably non-negative when
both could be ints).

### Float slots holding an int or bool (decision: tag sets)

Decision: a `bool` stored in an `int` or `float` slot is accepted and stays a bool (`i: int = True; print(i)` prints `True`,
`str(i)` is `'True'`). It is the same mechanism as int-in-float, not a second one: `rt_num` gets a third tag
`RT_NUM_BOOL 2` (`rt_num_bool(b)`), and the type `Num` (`Type_Kind.Num`) carries the **set of tags the value can have** in `Type.a`
(bit mask `NUM_INT 1, NUM_FLOAT 2, NUM_BOOL 4`, at least two bits; `TY_NUM` stays as the id of the generic entry, other masks are created with
`type_num(mask)`; a single bit means the plain type `int`/`float`/`bool`). The C type of every `Num` is `rt_num` whatever the mask;
the mask only lets the checker accept or reject (an `int` slot with mask `{int,bool}` never receives a `float`: a `{int,bool}` value
can flow into an `int` or `float` slot, a `{int,float}` value only into a `float` slot, anything else is rejected).

* A slot (annotated variable, parameter, return) declared `int` has the mask `{int}`, plus `bool` when a bool-typed or Num-with-bool value can reach it;
  declared `float`: `{float}`, plus `int` and/or `bool` for what can reach it; declared `bool` accepts only `bool`; `str`/`None` never mix.
  The checker computes the masks by the same monotone fixpoint (a slot's mask only grows; re-run until stable). A slot whose mask stays one bit is a plain C type.
* Expression types are masks: `+ - * // % **`: a combination with a possible float operand gives `float`, otherwise `int`
  (bool counts as int); the result mask is the union over the possible tag pairs (`bool + bool` is `int`; `Num{int,float} + int` is `{int,float}`);
  `/` is `float`; unary `-` / `abs` map bool to int; `& | ^`: `bool` when both operands are bool, `int` otherwise
  (two plain bools give plain bool; `Num{int,bool} & bool` is `{int,bool}`); `<< >>` give `int`; comparisons give `bool`;
  `int()` `int`, `float()` `float`, `bool()` `bool`, `str()` `str`; `min`/`max`/`and`/`or`/conditional expression return an operand unchanged
  (the tag survives): the result mask is the union of the operand masks, and operands of different numeric types (`bool`, `int`, `float`,
  `Num`) are allowed in them and give a `Num` of the union (`x: int = True if c else 2`; `min(True, 2)` prints `True`). Operands of different
  non-numeric types stay rejected.
* A `Num` whose mask contains `float` is rejected as an operand of `& | ^ << >> ~` (`unsupported operand type(s) ...`); `~` on a
  bool or on a Num whose mask has no float tag gives an `int` (CPython 3.12+ only prints a DeprecationWarning on stderr; stdout and exit code
  match; the emitter uses `~x` on ints and `rt_num_to_int(rt_num_xor(x, rt_num_int(-1)))` on a Num). `int ** int` with a
  non-literal Num exponent is not provably non-negative gives the tagged `Num` result (`rt_num_pow`, see "Numbers"); a `Num` base
  whose mask has `float` keeps the float rule of `**` above.
* Augmented assignment changes the tag: `i: int = True; i += 1` stores the int `2` (the target's mask must contain the result's tags).
* Runtime: every `rt_num_*` operation treats the bool tag as int for arithmetic (result tag int, float if the other side is a float),
  except `rt_num_and/or/xor` (bool with bool gives a bool tag), `rt_num_to_str` / `rt_write_num` (`True`/`False`), `rt_num_truthy`,
  `rt_num_to_int`, `rt_num_to_float`, `rt_num_cmp`, `rt_num_neg`, `rt_num_abs`, plus `rt_num_shl` / `rt_num_shr` for `<<` `>>`.
  The emitter converts with `rt_num_bool(x)` where a bool flows into a `Num` slot.
* Arithmetic promotion inside an expression is allowed and exact: `bool` operands count as `int`
  (`True + 1` is `2`); `int` mixed with `float` converts the int to double; the result is `float`.
  `/` always gives `float`. Unary `-`/`+` on `bool` gives `int`; `not x` is `bool`.
* `str`: `+` (both str), `*` with an int (either order), `==`, `!=`, `<`, `<=`, `>`, `>=` between two strs.
  `len(str)` counts Unicode code points (not bytes). Ordering by bytes equals ordering by code point for UTF-8.
* Comparisons: numeric types (`bool/int/float`) compare with each other (an int/float comparison must be exact,
  not done by converting the int to double: `rt_cmp_if`); `str` only with `str`; any other mix is rejected.
  `None`: `==` / `!=` with a `None` operand is accepted and is a constant (equal only when both sides are `None`; the operands are still
  evaluated once); `<`, `<=`, `>`, `>=` with `None` are rejected (TypeError in CPython). Chained comparisons evaluate each operand once.
* `in` / `not in`: only `str in str` (substring test, `rt_str_in(needle, haystack)`; `'' in s` is True; works on UTF-8), result `bool`.
  A non-str operand is rejected. `is` / `is not`: only `<expr> is None` / `<expr> is not None` or the reversed `None is <expr>` (one side is the literal `None`;
  `None is None` is True).
  The result is a constant (`True` only when the left side has type `None`: `None is None`), but the left operand is still evaluated once
  (a call to a `-> None` function keeps its side effects). Every other use of `is` is rejected (`'is' is only supported with None`).
  `in`/`is` may appear inside chained comparisons (decided, follow CPython): a chain expands pairwise like any other (`'a' in s < 'z'` is
  `'a' in s and s < 'z'`, each operand evaluated once); every pair still has to be a supported form (`str in str`, `x is None`, `None is x`).
* `and`/`or` return an operand. In a value context both operands must have the same type (else reject).
  In a *condition context* (`if`, `while`, `assert`, `not`, the test of an `if` expression, the operands of an
  `and`/`or` that is itself in a condition context) operands may have any types: the node gets `.Cond`,
  type `bool`, and only truthiness is computed. Truthiness: int/float != 0 (NaN is true), str non-empty, None false.
* `x if c else y`: both branches must have the same type.
* `min`/`max` (>= 2 args): all arguments str, or all numeric (bool/int/float/Num; mixed numeric types give a `Num` that keeps the tag
  of the chosen operand, see "tag sets"). Result: left fold keeping the first on ties:
  `max` replaces only if `later > current`, `min` only if `later < current` (matters for NaN and `-0.0`).
* `abs`: int (overflow check for `INT64_MIN`), float, bool (gives int). `len`: str only.
* `int(x)`: from int, bool, float, Num (truncate toward zero; NaN -> ValueError, +-inf -> OverflowError, out of int64
  range -> a big int, as in CPython), or a **str
  literal** (decided: only when the argument is a string *literal*, which `rt_str_to_int` parses at run time with CPython's rules; invalid text ->
  `ValueError` and exit 1, a value outside int64 -> a big int (`ValueError` beyond 4300 digits, CPython's limit); a str variable or any other str expression, and `int(s, base)`, are
  rejected; a literal containing a non-ASCII character is rejected because CPython's Unicode digit/space rules are not implemented). `float(x)`: int, bool,
  float, or a str literal (same rules, `inf`/`infinity`/`nan` in any case, `'1e500'` is `inf`). `str(x)`: any type; `bool(x)`: any type (truthiness). One-argument calls only; no-arg `int()`/`float()`/
  `str()`/`bool()` are rejected.
* `**`: `int ** int` (bool counts as int) with an exponent that is provably non-negative (a non-negative int literal or a
  `bool`-typed expression) has the result `int`, overflow checked, `0 ** 0 == 1`. With an exponent that may be negative (any other int
  expression: `2 ** n`, `x ** -1`) the result is a `Num` (int or float, decided at run time by `rt_num_pow`: `int ** negative int` is a float, as in
  CPython; it is never a complex number, so no further proof is asked). The warnings pass still models `int ** int` as an int.
  Also counted as proof (exact, the result stays an int; switches `CK_POW_EXTENDED_NONNEG` and `CK_POW_RANGE_VAR_NONNEG` in the checker):
  a `len(..)` or `abs(..)` call, a `range(...)` loop variable that is provably >= 0 and that the loop body never reassigns, a sum, product or
  floor quotient of such proofs, and `x % <positive int literal>`.
  **Any `**` with a float operand** (`float ** float`, `int ** float`, `float ** int`, a `Num` operand): rejected unless the **base is a
  non-negative numeric literal** (`2`, `2.5`, `0.0`) or the **exponent is a constant whole number** (an int literal, or a float literal with an
  integral value such as `2.0`, optionally negated: `-1`, `-2.0`). Reason: a negative base with a fractional exponent is a `complex` in Python.
  **Literal exponent (decided):** the exponent counts as a constant when it is one numeric literal, with any number of bracket pairs around it, optionally
  under one unary minus (that minus may itself have brackets around it or around the literal): `x ** -1`, `x ** (-1)`, `x ** ((-1))`, `x ** -(2.0)`,
  `x ** (-(2.0))`, `x ** -((1e300))`. The parser drops brackets, so the checker sees a literal or a single `Unary(Neg)` of one literal. No folding:
  `x ** (1 + 1)`, `x ** --2.0` and anything with a name or a call are not constants (error mentions the exponent).
  A huge whole-number exponent (`x ** 1e300`) is accepted and follows CPython: OverflowError (exit 1) when the result overflows, otherwise `0.0` / `1.0` as `rt_pow_f` computes.
  **Non-negative constant int base with an exponent from a float slot (decided)**: `3 ** f` (`f: float` holding bool, int or float) is accepted and
  dispatches on the exponent's tag at runtime like CPython: bool tag gives the int `3` / `1`; int tag >= 0 gives an int (overflow checked); int tag < 0 gives a
  float (`0 ** -1` is ZeroDivisionError); float tag gives a float with CPython's float errors. The result is a `Num` (`rt_num_pow`). Only for a float-slot
  (Num) exponent: an int-slot exponent that may be negative (`a: int = True; 3 ** a`) stays under the int rule and is rejected. `(-3) ** f` stays rejected.
  Accepted forms keep CPython's errors: `0.0 ** -1` -> `ZeroDivisionError`, overflow -> `OverflowError`; result type `float` (`Num` when an
  `int ** int` can be involved through a `Num` operand, see rt_num_pow).
* Floats: `+ - *` are plain IEEE; `/` raises `ZeroDivisionError` on a zero divisor; `//` and `%` follow CPython's
  `float_floor_div` / `float_rem` exactly (floor semantics, sign of the divisor, NaN/inf rules); `int / int` is
  correctly rounded like CPython's `long_true_divide` (not `(double)a / (double)b` for operands above 2**53).
* Ints are arbitrary precision (F13, "Big ints"); `+ - *`, unary `-`, `**`, `abs`, `//` (`INT64_MIN // -1`) leave int64 into a big int instead of
  failing. `//` and `%` floor toward negative infinity; zero divisor
  -> `ZeroDivisionError`. `<<` on ints (and bool) is accepted: `rt_ishl(a, n)`: `n < 0` -> `ValueError: negative shift count`; a result outside
  int64 is a big int (`0 << n` is 0 for any `n >= 0`; a count beyond what memory can hold is a `MemoryError`).
* Bitwise (decided): `>>` (`rt_shr(a, n)`: `n < 0` -> `ValueError: negative shift count`; `n >= 64` gives 0 for `a >= 0` and -1 for `a < 0`;
  arithmetic shift), `&`, `|`, `^`, unary `~` (`-x - 1`, cannot overflow) on int/bool. Precedence (low to high): comparisons, `|`, `^`, `&`,
  `<< >>`, `+ -`. Augmented `<<= >>= &= |= ^=`. Result type: `&`, `|`, `^` of two bools is `bool`; any other combination (a bool with an int, `<<`, `>>`) is
  `int`. `~bool` gives `-2` / `-1` as in CPython (the stderr DeprecationWarning is not reproduced). A `float` operand, or a `Num` whose mask has the float
  tag, of any bitwise operator is rejected with `unsupported operand type(s) for <op>: ...`.
* **Integer overflow becomes a big int (F13, "Big ints")**: `10 ** 19`, `9223372036854775807 + 1` and an integer literal beyond
  int64 compile to arbitrary-precision values instead of raising OverflowError. The emitter still never folds constants in C
  source in a way that can warn (no overflowing C constant expressions; always go through `rt_*` or the checked builtins).
* Literals: ints (decimal/hex/octal/binary, `_`), floats, `True`, `False`, `None`, strings. A float literal that
  overflows to infinity is rejected. Complex literals (`1j`) are rejected. Strings are UTF-8 and may contain non-ASCII text
  (source is UTF-8); `\x`, `\u`, `\U` escapes encode to UTF-8; escapes that denote a surrogate (U+D800..U+DFFF), e.g. `'\ud800'`,
  and `\N{...}` are rejected. Non-ASCII *identifiers* stay rejected. `--dump-tokens` text is `json.dumps` with `ensure_ascii` (`\uXXXX`).
* `__name__` evaluates to the str constant `"__main__"` (so `if __name__ == "__main__":` works); assigning it is rejected.
* Recursion: CPython raises `RecursionError` beyond its limit (1000); emitted functions call `rt_enter()` on entry and
  `rt_leave()` before every return so the binary fails the same way (`RecursionError: maximum recursion depth
  exceeded`, exit 1). The limit is calibrated against `python3`.

### Scoping and flow

* A function parameter without annotation: `untyped parameters are not supported yet`. A missing return annotation is rejected.
  (Decided design for a later milestone: "Untyped parameters: planned design" at the end of this document. Milestone 1 behaviour is unchanged.)
* `def` only at module level (no nested defs). Functions are not first-class values (a function name may only be
  called). User definitions may not shadow builtin names.
* A name assigned anywhere inside a function is local to it (no `global`/`nonlocal`, both rejected); functions only *read*
  module-level variables.
* **Definite assignment.** Flow analysis over `if/else` and loops decides where a variable is definitely assigned. A read of a variable that is
  *not* definitely assigned (for example the loop variable after a `for`, whose range may be empty) is accepted and compiled to a **run-time
  check**: the checker sets `Node_Flag.Maybe_Unbound` on the `Name` and `Symbol.needs_set_flag`; the emitter keeps a `rt_bool py_x_set` flag next
  to the variable (set on every assignment) and calls `rt_unbound("x")` when it is clear: `UnboundLocalError: cannot access local variable 'x' where it is not associated with a value` (module level: `NameError: name 'x' is not defined`), exit 1, exactly where CPython raises. A read that is certainly unbound (no assignment can precede it) is still a compile error.
  A function reading a module-level variable still requires the variable to be definitely assigned at every call from module level (execution-order rule below).
* A module-level function call executes the callee's body at that point. Therefore at every call made in module-level code
  the callee and every function reachable from it through calls must already be defined (their `def` statement precedes the
  call) and every module-level variable they read must be definitely assigned at that point. Otherwise reject.
  A function may call any module-level function (before or after it textually); only module-level *execution order*
  matters.
* Every non-`None` function must return on all paths: the body must end in `return`, or an `if/elif/else` whose
  branches all end that way, or `while True:` without `break`. Otherwise reject `missing return statement`.
* `for x in range(...)`: 1-3 arguments, each of type exactly `int` (`bool` and `float` are rejected), the target a plain name of
  type `int`. The range is evaluated once; the iteration count is computed without overflow
  (`rt_range_len`, step 0 -> `ValueError`); assignments to the loop variable inside the body do not change the iteration.
  `while ... else`, `for ... else`, `break`/`continue` outside a loop are rejected.
* `print(*values, sep=str, end=str)`: any supported type for values; `sep`/`end` must be `str` or the literal `None`.
  Other keywords (`file`, `flush`) are rejected. `print(f())` where `f` returns `None` prints `None`.
  The value of a `None`-typed call may be used (the emitter writes `(call, RT_NONE)`).
* `assert test[, msg]`: on failure `AssertionError[: str(msg)]`, exit 1; `msg` is evaluated only on failure.
* Evaluation order is Python's: left to right, operands of one operator before the operator runs. The emitter lowers every
  expression to **three-address statements** (every non-atomic operand is stored in a temp `t<N>` in order, `and`/`or`/
  `if`-expressions/chained comparisons become `if` statements), because C does not sequence operands or call arguments.

### Runtime errors

One line `<ErrorName>: <message>` on stderr after flushing stdout, exit code 1: `ZeroDivisionError`, `OverflowError`
(`integer result does not fit in 64 bits`), `AssertionError`, `ValueError`, `RecursionError`, `MemoryError`.

## Runtime API (`runtime/rt.h`)

The runtime must be warning free under `cc -std=c11 -Wall -Wextra -Werror` (clang on macOS, gcc on Linux) together with
the generated code, and must not need anything beyond libc and libm. Names (and signatures) below are the contract; the
runtime may add internals but not rename these. Trivial ones may be `static inline` in the header.

```c
typedef int64_t rt_int; typedef double rt_float; typedef bool rt_bool; typedef int8_t rt_none;
#define RT_NONE ((rt_none)0)
typedef struct { const char *p; int64_t len; } rt_str;            /* len in bytes */
#define RT_STR(lit) ((rt_str){ "" lit, (int64_t)(sizeof("" lit) - 1) })   /* literal with escapes, embedded NULs ok */

void rt_init(void);                    /* stdout buffer, string arena */
void rt_finish(void);                  /* flush stdout */
void rt_enter(void); void rt_leave(void);                         /* recursion depth, fails like CPython */
_Noreturn void rt_fail(const char *error_name, const char *message);   /* flush stdout, `Name: msg` on stderr, exit(1) */
_Noreturn void rt_overflow(void);                                      /* OverflowError: integer result does not fit in 64 bits */
_Noreturn void rt_assert_fail(void);                                   /* AssertionError */
_Noreturn void rt_assert_fail_msg(rt_str message);                     /* AssertionError: message */
_Noreturn void rt_unreachable(void);

rt_int rt_add(rt_int, rt_int);  rt_int rt_sub(rt_int, rt_int);  rt_int rt_mul(rt_int, rt_int);
rt_int rt_neg(rt_int);  rt_int rt_abs(rt_int);
rt_int rt_floordiv(rt_int, rt_int);  rt_int rt_mod(rt_int, rt_int);  /* ZeroDivisionError; floor semantics */
rt_int rt_pow(rt_int base, rt_int exp);                                 /* exp >= 0 guaranteed by the checker */
rt_float rt_truediv_int(rt_int, rt_int);                                /* correctly rounded */
rt_float rt_truediv(rt_float, rt_float);
rt_float rt_floordiv_f(rt_float, rt_float);  rt_float rt_mod_f(rt_float, rt_float);  rt_float rt_pow_f(rt_float, rt_float);
int rt_cmp_if(rt_int a, rt_float b);  int rt_cmp_fi(rt_float a, rt_int b);   /* exact: -1, 0, 1, or 2 if unordered (NaN) */

rt_str rt_str_concat(rt_str, rt_str);  rt_str rt_str_repeat(rt_str, rt_int);  rt_int rt_str_len(rt_str);   /* code points */
int rt_str_cmp(rt_str, rt_str);        rt_bool rt_str_eq(rt_str, rt_str);

rt_str rt_int_to_str(rt_int);  rt_str rt_float_to_str(rt_float);  rt_str rt_bool_to_str(rt_bool);   /* float: CPython repr */
rt_int rt_float_to_int(rt_float);  rt_int rt_str_to_int(rt_str);  rt_float rt_str_to_float(rt_str);

void rt_write(rt_str);  void rt_write_int(rt_int);  void rt_write_float(rt_float);  void rt_write_bool(rt_bool);

uint64_t rt_range_len(rt_int start, rt_int stop, rt_int step);          /* ValueError on step 0 */
rt_int rt_range_at(rt_int start, rt_int step, uint64_t k);              /* start + k*step, wrapping arithmetic */
```

`print(a, b, sep=s, end=e)` is emitted as `rt_write_X(a); rt_write(s); rt_write_X(b); rt_write(e);` after all
operands are evaluated. `None` is written with `rt_write(RT_STR("None"))`.

## Rejected constructs

Every one is a compile error `file:line:col: error: <message>`. Reasons: *not in milestone 1* (the construct is planned or just
out of scope) or *cannot match CPython* (listed again under Known gaps).

Banned for good (`eval`, `exec`, `compile`: "dynamic code execution is not supported and never will be"). Monkey-patching, `setattr`/`getattr`
with non-constant names, `__dict__`, `__class__` changes and metaclasses are not supported yet (they need slots, planned): they are rejected
because their syntax (attribute access, classes) is rejected.

Lexer (CPython-like wording): unterminated or mismatched brackets, bad dedent ("unindent does not match any outer indentation level"), tabs/spaces
mixed inconsistently, a lone `\r` as line ending, non-printable characters, invalid number literals (`01`, `1__0`, bad digits), unexpected EOF.
Driver: a UTF-8 byte order mark, NUL bytes, invalid UTF-8, files over 4 GB.

Parser (not in milestone 1): classes; list/dict/set/tuple displays, comprehensions and generator expressions; subscripts and attribute access;
lambda; f-strings; bytes literals; triple-quoted strings (the spec accepts only single-line strings); imports; `try`, `with`, `raise`, `del`, `global`,
`nonlocal`, `match`, `type` statements and type parameters; decorators; `async`/`await`/`yield`; the walrus `:=`; `@`; `...`; imaginary literals;
star arguments and parameters, default values, `/` in parameters, keyword-only markers; tuple targets and unpacking, assignment targets other than
plain names, chained assignment with an annotation; `for`/`while ... else`; nested `def`; `for` over anything but `range(...)` (checker).
Parser (cannot match CPython): float literals that overflow to infinity, `\N{...}` escapes and surrogate escapes (`'\ud800'`: CPython
cannot print them), non-ASCII identifiers.

Checker (not in milestone 1): types other than `int`, `float`, `bool`, `str`, `None`; untyped parameters ("untyped parameters are not supported
yet"); missing return annotation; keyword arguments on user functions; functions as values; calling a variable; `print` keywords other than
`sep`/`end`; `min`/`max`/`len`/`abs` outside their documented argument types, `min`/`max` of one iterable; `range` outside a `for`; builtins other
than the ten listed; dunder names other than `__name__`; shadowing a builtin; function redefinition; duplicate parameters; re-annotating a variable;
changing the type of an inferred variable; `str % x` formatting; `is`/`in` forms other than `x is None` and `str in str`.
Checker (cannot match CPython): a negative or unknown base with a non-constant fractional exponent (a complex number in CPython);
`int()`/`float()` of anything but an ASCII string literal;
reading a variable that no assignment can reach (compile error, exactly what CPython reports at run time as UnboundLocalError/NameError); a call at module level
that runs a function defined later or reading a not yet assigned global (execution-order rule).

## Tests

`python3 tests/run_tests.py` runs `tests/run` (differential against `python3`), `tests/reject`, `tests/runtime` (runtime errors), a build smoke test,
## String appends (growable buffers)

**Why.** `s += x` used to be `rt_str_concat`: allocate `len(s) + len(x)` bytes from the arena and copy both. The arena never frees, so `n` appends to one
string allocated and copied about `n * L / 2` bytes (`L` = final length). `bench/string_append.py` (200,000 appends, final length 436,524) took 65 s and
reached a footprint of 48 GB (11.9 GiB resident); the same loop with 5,000, 10,000 and 20,000 appends peaked at about 0, 115 and 440 MB: doubling the appends
quadrupled the memory, which is what a copy per append that is never freed predicts.

**Layout.** A string value is still `rt_str { const char *p; int64_t len; }`, UTF-8, not NUL terminated, immutable. Nothing about it changed: literals, slices
(`s.p + start`), `rt_str_index` results and every other producer are as before. A *buffer* is one `rt_alloc_atomic` block of `cap` bytes whose first `used` bytes
hold characters; a string built in a buffer has `p == base` (the start pointer `rt_alloc_atomic` returned) and `len <= used`. The runtime keeps a weak registry
(`sbuf` in `runtime/rt.c`: an open-addressing table allocated with `calloc` outside the GC heap, keyed by `base`) of `{base, used, cap, ncp}` for every live buffer; `ncp` is the number of code
points in `[0, used)`. Only results of at least 256 bytes (`SBUF_MIN`) get a buffer; shorter ones are exact copies as before.

**Contract.**
* `rt_str_append(a, b)` and `rt_val_append(a, b)` return the same value as `rt_str_concat` / `rt_val_add` (an empty operand returns the other one; two Values that are
  not both str behave exactly like `rt_val_add`, including its `TypeError`). The emitter calls them for `x += v` with any target (name, global, field, item) and for the
  `+` chain that starts at the plain name x in `x = x + a + b` (`em_appending`, `em_append_pattern` in `src/emitter.odin`). Every other `+` stays `rt_str_concat`: an exact
  copy with no spare room, so `a + b` in an expression costs no extra memory. Choosing append or concat can only change speed, never the value.
* **Rule 1: bytes below `used` are never written again.** The only write into a buffer is at `[used, used + len(b))`, and it happens before any string refers to
  those bytes. So every string that points into `[0, used)` keeps its value, hash and code point count for ever.
* **Rule 2: a string may extend its buffer in place only if `a.p == base && a.len == used && cap - used >= b.len`.** Then the bytes after `a` belong to no string. The
  append copies `b` there, moves `used` and returns `{a.p, a.len + b.len}`; `b` lies below `used` or in another block, so it never overlaps the target (`s += s` is fine).
* **Otherwise** (not at the end, not a start pointer, or no room): a result under 256 bytes is an exact copy; a longer one gets a new buffer with `cap = 2 * n`
  (`1.5 * n` above 64 MiB), `a` and `b` are copied into it and it is registered. The old buffer stays as it is, valid for every string that points into it. Growth is
  geometric, so appends are amortised O(len(b)).
* **Why aliasing is correct.** `t = s` copies `{p, len}`; both end at `used`. The first of them to append moves `used`; from then on the other no longer ends at `used`,
  so its append takes the copy path and the first one's bytes are untouched. The same holds for a string passed to a function, stored in a list, dict or field, or
  used as a dict key: all of them are `{p, len}` copies of bytes that Rule 1 freezes. A prefix of a string (`s[:k]`, an older snapshot) has `len < used` and always
  copies. Two Values holding the same str share the header or the bytes, never a mutable header (`rt_val_append` boxes the result in a new 16-byte header).
* **`len(s)`** is O(1) for a string that ends at `used` (`rt_str_len` reads `ncp`, which every in-place append updates by the code points of `b`); other long strings are
  counted by scanning, as before. The one-entry cache in `str_ncp` (`rt_str.inc`) is keyed by `(p, len)` and is cleared (`rt_str_ncp_clear`) on every GC sweep so a
  recycled address can never return a stale code-point count.
* **Memory API.** Buffers come from `rt_alloc_atomic` (pointer-free GC blocks) and the `sbuf` registry table lives outside the GC heap (`calloc`/`free`) and is NOT
  rooted. The collector recognises both start pointers and interior pointers (slices and `rt_str_index`), so a buffer stays alive while any string or slice points into
  it. During each GC cycle, after marking and finalizer rescue and before dead blocks are freed or reused, `rt_sbuf_sweep` drops every unmarked entry from `sbuf_tab`
  and compacts/shrinks the table.
* **Not append paths.** `s *= n` is `rt_str_repeat` and `s %= x` is `rt_str_format`: one allocation of the result each, like CPython. `s = t + s` (prepend), `d[k] = d[k] + x`
  and `self.s = self.s + x` are O(len) per operation in CPython too; canopy does the same work (dead intermediates are reclaimed by the garbage collector; see "Garbage collector" and `docs/GAPS.md`). The same holds for `lst = lst + [x]`; `lst += [x]` and `lst.append(x)` are amortised O(1) (`list_reserve` grows by 1.5).
* **Measured.** `bench/string_append.py` after the change: median 4.1 ms (python3 700 ms in the same session), peak resident 3.0 MiB (python3 14.4 to 15.0 MiB).
  Tests: `tests/run/str_append_aliasing.py`, `tests/dynamic/dyn_str_append_value.py`, `tests/dynamic/err_dyn_str_append_int.py`, `tests/run/str_append_large.py` (runs under
  `# max-mem-mb: 256` and `# max-seconds: 5`), and `tests/fuzz_str_append.py` (random programs with aliasing, compared with `python3`).

## Tests

`python3 tests/run_tests.py` runs `tests/run` (differential against `python3`), `tests/reject`, `tests/runtime` (runtime errors), a build smoke test,
the lexer test against `tokenize` and `mypy --strict` on `tests/run`.

## Known gaps

Each construct below is rejected (or differs on purpose) because an exact match with CPython is not feasible in this milestone, or by design.

Current list: `docs/GAPS.md`.

* **Integers beyond 64 bits** are implemented (F13, "Big ints"); the 64-bit `OverflowError` rule is gone. What remains is listed in `docs/GAPS.md`:
  `range()` with a bound beyond int64, the fixed 4300-digit int-string limit, and the speed and memory of big numbers.
* **Complex numbers**: `x ** y` with a float operand is rejected unless the base is a non-negative literal or the exponent a literal whole number
  (decided). `float ** int-variable` can never be complex and could be matched exactly; it is rejected only because of that decided rule.
* **`int(s)` / `float(s)` of a str that is not a literal**, `int(s, base)`, and literals with non-ASCII characters (CPython's Unicode digit and
  whitespace tables are not implemented).
* **Non-ASCII identifiers, `\N{...}` and surrogate escapes** (decided).
* **Variables first assigned inside a loop body and read earlier in that body**: CPython accepts, canopy rejects ("type is not known yet").
* **A bool, int or float stored into an inferred (not declared) variable of another type** is rejected; only declared slots hold tagged values.
* **Recursion**: `RecursionError` is emulated with CPython's limit (depth 999 from module level fails like CPython 3.12/3.13/3.15). The C stack is
  the default 8 MB; a function whose frame is over about 8 KB, recursed to the limit, would crash instead.
* **Memory**: runtime strings are never freed; `str * n` above 16 GiB is a `MemoryError`.
* **Error text**: only the first line `<ErrorName>: <message>` on stderr is produced, no traceback; ZeroDivisionError messages use the 3.12 wording.
  The DeprecationWarning of `~bool` is not printed.
* **Targets**: milestone 1 was tested on macOS (Apple clang). Milestone 2 also compiled the runtime and the generated C of `tests/run`, `tests/dynamic` and
  `tests/codon_gap` with GCC 14.4.0 on Linux (Docker image `gcc:14`, aarch64 container) at `-std=c11 -Wall -Wextra -Werror -O2`. x86-64 Linux was not tested.
  The C is plain ISO C11 with no compiler extension (see "Portable C (plain C11)" at the end of this file).

## Untyped parameters: planned design (decided, not built in milestone 1)

In a later milestone, a function parameter without an annotation is compiled as **one specialised copy of the function per
argument-type combination used in the program**, as Codon does: `add(1, 2)` and `add('a', 'b')` produce two C functions, each with plain C
types, found by inferring the argument types at every call site. The tagged runtime value (`rt_num` and its later tags) is **not** the
mechanism for untyped parameters or untyped code. It is only for values whose type cannot be worked out at compile time. Today that is a
slot declared `float` or `int` that an int or bool can reach (see "Float slots holding an int" and "tag sets" above).

Milestone 1 behaviour is unchanged: an unannotated parameter is still rejected with `untyped parameters are not supported yet`.
Nothing in the current design blocks the planned copies: the checker already keeps one function type per symbol, and a specialised copy
would be one more symbol with its own `Func` type and a mangled name in the generated C.

# Milestone 2: dynamic features (the contract of the stages; written before the implementation)

Goal: the 20 programs of `tests/codon_gap/` compile and match `python3`. This section is the contract between parser, checker, emitter and
runtime for the new features. Where it contradicts a milestone-1 statement above, this section wins; the contradictions are listed in
"What changes from milestone 1". The correctness rule is unchanged: a binary never differs from CPython (apart from the decided 64-bit
`int`); a construct whose behaviour cannot be matched is rejected at compile time and listed under "Known gaps (milestone 2)".

## M2.1 Principle: gradual typing

The checker still gives every expression one static type. Where it cannot determine **one** type, the type is `Value` (C `rt_val`, a tagged
value) instead of an error. Everything else keeps its plain C type (`rt_int`, `rt_float`, `rt_bool`, `rt_str`, ...). A `Value` is never used
where one type is known. Declared scalar annotations (`int float bool str None`) keep their milestone-1 meaning (checked at compile time,
`Num` tag sets for `float`/`int` slots that an int/bool can reach).

**Types added** (`Type_Kind`; ids are assigned by `common.odin`): `List`, `Dict`, `Tuple` (no element type: **the elements of every container are
`Value`**, decided simplification, see P1), `Instance` (`a` = class id), `Class_Obj` (`a` = class id; the class itself as a value),
`Value`, `Type_Obj` (the result of `type(x)`; only `.__name__` may be applied to it), and the existing `Func` and `Num`.
`Num` is a `Value` restricted to the numeric tags and uses the same C type (`rt_val`; `rt_num` stays as a typedef).

**Join.** The type of an unannotated variable is the join of the types of everything assigned to it anywhere in its scope (flow-insensitive),
computed by the same kind of monotone rounds as the milestone-1 slot fixpoint. `join(t, t) = t`; two members of `{int, float, bool}` give the
`Num` of the union of their tags; anything else gives `Value`; `Value` absorbs everything. The same join gives the type of `a if c else b`,
of `a or b`, `a and b`, of the return type of a function (all `return` expressions; a path that falls off the end contributes `None`),
and of the elements stored into a field. An **annotated** variable is a hint, not an enforced type (the new rule replacing P3/P4):
a value that does not fit its annotation produces the default warning and widens the slot to a tagged `Value` (or a `Num` tag set for the
numeric tolerances), so the compiled program ignores annotations and behaves like CPython. Annotation mapping: `int float bool str` and `None` as in milestone 1; `list`, `list[X]`, `dict`, `dict[K, V]`, `tuple`, `tuple[...]`
give `List`/`Dict`/`Tuple` (the arguments are checked to be well-formed annotations and ignored); `Union[...]`, `Optional[X]` and the PEP 604 spellings `X | Y` and `X | None`
(any number of members, any order, duplicates allowed; `X | None` and `None | X` mean `Optional[X]`; no `typing` import needed) give `Value`; a class name gives `Instance`;
string annotations, forward annotations, `from __future__ import annotations`, and `X | Y` outside annotations (`canopy` has no `types.UnionType`) are rejected; anything else is rejected `unsupported type annotation`.

**Conversions.** The emitter inserts a conversion wherever an expression's type differs from its destination (assignment, argument, return,
container store, operator operand): plain -> `Value`: box (`rt_val_int(x)` ...); `Num` -> `Value`: no-op; `Value` -> plain or `Num`: unbox with a
run-time tag check (for a slot the warning plan proved compatible with its annotation, e.g. an annotated function returning a `list[int]` item;
a mypy-clean program never sees a tag mismatch). Where the warning plan found an annotation mismatch or could not prove the value fits, the
checker widens the variable/parameter/return to a tagged `Value` instead, so no checked unbox runs and an accepted program never raises a
`TypeError` that CPython would not raise (see "Warnings"). The checker never reports a `Value` -> declared-type flow as an error.

**Operators.** If both operand types are plain scalars the milestone-1 typing rules apply unchanged. If either operand is `Value` the operation
is dynamic: `rt_val_add(a, b)` etc., the result is `Value` (comparisons, `in`, `not`, `isinstance`, `is None` give `bool`), and every
combination CPython supports is implemented by the runtime (numeric tags per milestone 1, `str + str`, `str * int`, `list + list`, `list * int`,
`tuple + tuple`, comparisons of numbers, of two strs, of two lists/tuples element-wise, `==` of anything). An operand combination CPython
rejects raises `TypeError: unsupported operand type(s) for +: 'int' and 'str'` at run time (exit 1). A **statically known** ill-typed scalar
operation (`1 + 'a'`) stays a compile error in ordinary code (milestone 1) and becomes the same run-time `TypeError` inside a specialised copy of a
function (M2.6), because that code may be dead for the types of that copy (P2).

## M2.2 Item 1: containers

Syntax: list/dict/tuple displays (`[]`, `[1, 2]`, `{}`, `{'a': 1}`, `()`, `(1,)`, `(1, 2)`), subscripts `x[i]`, slices `x[a:b]`, `x[a:b:c]` (any part
optional), list and dict comprehension-free **list comprehensions** `[e for t in it if c]` (one or more `for` clauses, any number of `if`), generator
expressions as the sole argument of a call (fused into the consumer's loop and lazy; the earlier eager list, P5, is superseded: see "Generator expressions"), subscript/attribute/tuple targets of assignment
(`x[i] = v`, `x[i] += v`, `o.a = v`, `o.a += v`), `del x[i]`, `del o.a`, method calls `x.m(args)`, and `for` over any iterable.
Not supported (rejected with a clear message): sets, dict comprehensions, tuple unpacking targets (`a, b = ...`), starred expressions, `del x`, `*args`.

Semantics (all checked against `python3`): indexing with negative indices and `IndexError: list index out of range` / `tuple index out of range` /
`string index out of range`; `KeyError: <repr of key>`; slicing with all `step`/clamping rules (also on `str`, by **code point**); `len` of
list/dict/tuple/str; `in`/`not in` for list, tuple, dict (keys), str (substring); `for` over list (live: appending during iteration is seen), tuple,
str (code points), dict (keys, insertion order; `RuntimeError: dictionary changed size during iteration`), `range`, and the views `d.keys()`,
`d.values()`, `d.items()` (items are 2-tuples); `list.append`; `list(x)` of any iterable, `tuple(x)` likewise; `sum(iterable)` (ints, floats, bools; start 0);
`x == y` deep equality (a list never equals a tuple; `1 == 1.0 == True`); ordering `<` of two lists or two tuples (lexicographic) and of numbers and
strs; **dicts keep insertion order**, deleting then re-inserting a key moves it to the end; keys may be `int`, `float`, `bool`, `str`, `None`, tuples
of those (`1`, `1.0` and `True` are the same key); other keys (`list`, `dict`) give `TypeError: unhashable type: 'list'`.
`repr`/`str`/`print` of containers use CPython's exact format: `[1, 'a', None]`, `{'a': 1}`, `(1,)`, `(1, 2)`, `[]`, `{}`, `()`, strings by
`repr` quoting rules (`'it\'s'` -> `"it's"`, escapes `\n \t \\ \x.. \u....`, non-printable code points escaped as CPython does: the runtime ships a
table generated from `python3`'s `str.isprintable()`), floats by `repr`, nested containers, `True`/`None`. Strings: `s[i]`, `s[a:b:c]`, `for ch in s`,
`ord`, `chr`, `s.upper()`, `s.lower()` (full Unicode simple case mapping and the special cases of CPython from a generated table; other `str` methods
are rejected), `str * int`, `in`.
Builtins added: `repr`, `type` (only as `type(x).__name__`, a `str`), `isinstance(x, T)` (`T` one of `int float bool str list dict tuple`, a class name, a
tuple of those, or a PEP 604 union `X | Y` of those treated like a tuple; `None` as a member of such a union (`int | None`) tests for a None value like CPython (`ISA_NONE`), while `None` inside a tuple is an ordinary value that raises TypeError when reached; `isinstance(True, int)` is True; `object` as a member makes the answer True; any other type argument, such as a variable, `type(x)`, a nested tuple or a literal that is not a type, is an ordinary value that the run time tests in order (`rt_f3_isinstance`, TypeError `isinstance() arg 2 must be a type, a tuple of types, or a union` when a member is reached that is not a class), and `issubclass(c, object)` is True for a class), `list`, `tuple`, `sum`, `ord`, `chr`, `hasattr`/`getattr`/`setattr` (item 7).

Runtime layout (C): `rt_list { int64_t len, cap; rt_val *items; }`, `rt_tuple { int64_t len; rt_val items[]; }`,
`rt_dict` = insertion-ordered compact hash table (dense entries array with tombstones plus an open-addressing index, like CPython 3.7+),
all allocated from the runtime arena (never freed, P7). Static types `List`/`Dict`/`Tuple` are the pointers `rt_list *`, `rt_dict *`, `rt_tuple *`.

## M2.3 Item 2: classes

Accepted: `class C:` (no bases, no decorators, no keywords) whose body holds `def` methods (first parameter is the receiver, any name), `pass`, and a
docstring-style string statement; module level only. `C(args)` allocates an instance and runs `__init__` if the class has one (no `__init__`:
no arguments). Fields are the names assigned as `self.x = ...` in any method (and, item 7, assigned from outside). Attribute read/write,
method calls `o.m(args)`, `isinstance(o, C)`, `type(o).__name__` (the class name), `print`/`str`/`repr` of an instance
(`<__main__.C object at 0x...>`, the address is not reproducible; tests do not print it). Rejected: base classes, `__slots__`, class-body
assignments other than methods, nested classes, special methods other than `__init__` (`__str__`, `__eq__`, ... are known gaps), `@staticmethod` and any decorator.
Instance = `struct cls_<Name> { rt_obj hdr; rt_val <field>...; }` with one `rt_val` per field (field types are `Value`, P1); static `Instance(c)` is
`struct cls_<Name> *`; methods are C functions `py_<Class>_<method>` whose first parameter is the instance pointer; a call through a statically known
receiver and an unpatched method is a **direct C call**.

*As built.* A class is `struct cls_<Name> { rt_obj hdr; rt_val f_<field>...; uint8_t has_<field>...; }` plus a static `rt_class` descriptor
`{name, fields, nfields, slots, nslots, cattrs, ncattrs, size, construct, extra, ready}` (field table entries `RT_FIELD(name, offsetof, present_offset or -1)`,
method slot entries `RT_SLOT(name)`, class attribute entries `RT_CATTR(name)`; the layout is documented above `struct rt_class` in `runtime/rt.h`).
`rt_obj { rt_class *cls; void *extra; }` is the instance header; `extra` is the lazily allocated per-instance table. The class statement runs `rt_class_define`
to fill the method slots with `rt_func` values when it executes. Methods get no per-argument-type copies: their unannotated parameters are `Value`. A field
with a present flag is read through the flag; an absent field raises `AttributeError: 'C' object has no attribute 'x'` (`rt_attr_fail_obj`).
Method C names are `py_<Class>_<method>` (underscores are added on a clash with a global, a function instance or another method).

## M2.4 Item 3: imports

Accepted: `from typing import Union, Optional` (one or both names, no `as`, no `*`) and a plain `import sys` (see M2.13), only at module level before use.
The typing names are valid only inside annotations. Every other import form is rejected: `import x`, `from x import y`, `from typing import Any`,
`import sys as s`, `from sys import argv`, `import sys, os`, relative imports.
(Design decision: `import sys` was initially allowed with only `sys.argv`, resolving the conflict with `tests/codon_gap/var_types_branch.py`.)

## M2.5 Item 4: one copy of a function per argument-type combination

A `def` parameter without annotation is allowed (it replaces "untyped parameters are not supported yet"). Annotated parameters keep their declared
type. A parameter may have a **constant default** (`int`/`float`/`str`/`bool`/`None` literal, optionally negated); other defaults are rejected.
A return annotation is optional; without it the return type is inferred. The checker keeps a table of **function instances**:
`(function, tuple of parameter Type_Ids)` -> `Func_Instance{ symbol, cloned Func_Def node, param types, return type, c name }`. Every call to a
module-level function whose parameters are not all annotated looks up (or creates) the instance for the static types of its arguments (a missing
argument takes the type of its default). The instance's body is a **deep copy of the Func_Def subtree** (flat nodes appended to `nodes`), so every
copy has its own node types and local symbols. Return type = join of the returns of the copy; a recursive call inside the copy being checked uses the
current estimate (rounds to a fixpoint). `Value`-typed arguments produce the instance whose parameter is `Value`. At most 32 instances per function:
the rest collapse into the all-`Value` instance. Fully annotated functions have exactly one instance (as in milestone 1). C names are
`py_<name>` for the first/only instance and `py_<name>__<n>` otherwise. Only instances reachable from module-level code in the final round are emitted.
Keyword arguments in calls to user functions: still rejected. Inside an instance the static types of the parameters are the instance's, so
`isinstance(x, int)` with `x: int` is the constant True.

*As built.* The instance key uses only the types of the unannotated parameters. A parameter type that does not settle becomes `Value`; a function with more
than 32 instances sends the rest to the all-`Value` instance. Return types come from a monotone fixpoint (an estimate that is still unknown becomes `None`
before the final strict round). Inside an instance (a "specialised copy") an ill-typed operation is not a compile error: the node gets `Node_Flag.Rt_Error`
and the emitter raises the `TypeError`/`AttributeError` CPython would raise when that node runs (P2); `==` and `!=` between unrelated plain types are the constants
False/True, as in CPython. Unsupported-feature errors (for example `%` formatting, keyword arguments, closures) stay compile errors inside copies.

## M2.6 Item 5: functions as values

A function name is a value of `Func` type. Accepted: `name = other_function`, `old = price`, a second `def` of the same name, `lambda params: expr`
(compiled as an anonymous module-level function; a lambda that uses a variable of an enclosing function is a closure, see "Closures, cells,
decorators and descriptors"), passing and returning functions, calling a variable or any `Value` that holds a function. A module-level name that is bound more than
once to a function (two `def`s, or `price = cheap`, or any assignment to a name that is also a `def`) becomes a **slot**: a global `rt_val` holding
an `rt_func *`; calls to it go through the slot (looked up at call time, so an old caller sees the new binding, as in CPython) with the dynamic
calling convention. Dynamic calling convention: `rt_func { rt_val (*fn)(rt_val *args, int64_t nargs); const char *name; int64_t nparams, ndefaults; rt_val *defaults; }`;
the `fn` of a function is a **thunk** that unboxes its arguments into the all-`Value` instance (or the unique instance) and boxes the result;
wrong argument count raises `TypeError: f() takes N positional arguments but M were given` (CPython 3.12 wording). Statically bound calls (the callee name is bound
exactly once) stay direct calls.

*As built.* A function name or lambda read as a value is `rt_val_func(<cname>__fn)`; each function used as a value has a thunk
`rt_val <cname>__thunk(rt_val *args, int64_t nargs)` and an `rt_func` record created with `rt_func_new_pn` (parameter names for CPython's
`missing 1 required positional argument: 'y'`, boxed defaults). A slot is one global `Value` symbol; every `def` of that name assigns it at its position, and
calls through it use `Method.Call_Value` (callee evaluated first, copied to a temp, then the arguments, then `rt_val_call`). Wrong argument counts through a
value are run-time `TypeError`s; a wrong count to a statically bound function stays a compile error. An `o.m` bound-method value is `RT_T_BOUND` in the
runtime, but the checker rejects methods used as values (known gap).

## M2.7 Item 6: the tagged value

`rt_val` extends the milestone-1 `rt_num`: `{ uint8_t tag; union { rt_int i; rt_float f; rt_bool b; const rt_str *s; rt_list *l; rt_dict *d; rt_tuple *t;
rt_obj *o; rt_class *c; rt_func *fn; } }` (16 bytes). Tags: `RT_T_INT 0, RT_T_FLOAT 1, RT_T_BOOL 2` (the milestone-1 values `RT_NUM_*`, unchanged)
then `RT_T_NONE, RT_T_STR, RT_T_LIST, RT_T_DICT, RT_T_TUPLE, RT_T_OBJ, RT_T_CLASS, RT_T_FUNC`. `typedef rt_val rt_num;` and every existing `rt_num_*` function keep
their name and meaning; the new generic operations are `rt_val_*` (arithmetic, comparison, equality, hash, truthiness, `str`, `repr`, `len`, getitem,
setitem, slice, contains, iteration, method call by name, attribute get/set by name, isinstance, type name, call). `Value` is used only where the checker
cannot find one type: the join of different types (variables, branches, returns), the elements of containers, fields, `Union`/`Optional`, results of
dynamic operations.

*As built.* Extra tags beyond the list above: `RT_T_VIEW 11` (the result of `d.keys()/values()/items()`), `RT_T_RANGE 12` (a `range` used as a value),
`RT_T_BOUND 13` (a bound method), and `RT_T_DUMMY 255` (internal dict tombstone). The union members are `i f b s l d t o c fn w r m`. A str value holds a pointer to
an arena allocated `rt_str` header (boxing copies the 16-byte header, not the characters). A bool keeps its value in `v.i`. Everything is allocated from the
runtime arena (`rt_alloc`, 16-byte aligned) and never freed. `rt_dict` is a CPython-style compact table with a `keykind` field that mirrors CPython's resize
when a str-only dict gets its first non-str key, so iteration under mutation behaves like CPython. Unicode data (`isprintable`, `upper`, `lower`, final sigma)
is generated by `tools/gen_unicode_tables.py` into `runtime/unicode_tables.h`.

## M2.8 Item 7: run-time changes of classes and names

Only classes and names that are the target of such a statement use the slow paths; all other classes keep direct fields and direct calls.
The checker finds the targets from the whole program (every patch target is visible in the source, as decided in milestone 1):
* **Method assigned to a class or replaced** (`Dog.speak = f`, `Greeter.hello = loud`): the method name of that class becomes a **function-pointer slot**
  `cls_<Name>.slots[k]` (an `rt_val` holding an `rt_func *`); calls `o.speak()` read the slot (`rt_call_slot`), whether the name was a `def` method or
  new. `hasattr(o, 'speak')` is true once the slot is set.
* **Function assigned to one instance** (`a.show = f` / `lambda`): a **per-instance slot**, checked before the class slot (an instance attribute table
  `rt_obj.extra`, allocated on first use, lookup by interned name id); the receiver of the call is not bound (as in CPython, the function is called
  with the arguments given).
* **New attribute assigned from outside** (`p.label = ...`, `Config.debug = ...` with a constant name): the name is visible, so the class gets a field
  for it at compile time (`present` flag per such field; class-level attributes are fields of the class record `cls_<Name>.cattrs`, read through the
  instance when the instance has no field of that name). Reading it before it is assigned raises `AttributeError: 'Point' object has no attribute 'z'`
  (class: `type object 'Config' has no attribute 'debug'`).
* **`del o.a`**: a **present flag** per deletable field; reading a deleted field raises `AttributeError`; `hasattr` reads the flag.
* **`setattr` / `getattr` / `hasattr` / `delattr` with a computed name** (and `getattr(o, n, default)`): a **name -> field table per class**
  (`rt_class.fields[]` name id, offset, present-flag offset) and a **per-instance hash table** for names that are not fields; `getattr` with a default
  returns the default when absent. Classes that are targets of a computed-name `setattr` keep all fields as `Value`.
* **`globals()[name]`**: reading and replacing module-level names. Every module-level name that can be the target (all of them when the key is not
  a constant string; the single name when it is) is addressable through a **name -> global slot table** (`rt_globals`, name id -> `rt_val *`);
  module-level functions in the table are slots (M2.6).
Constant-name `getattr/setattr/hasattr/delattr` are compiled like `o.name`, `o.name = v`, a present-flag test and `del o.name`.

*As built.* Lookup order of `o.name` follows CPython (not the order in the first draft): the instance's `extra` table, the instance field (when present),
the class method slot (when set), the class attribute, the class `extra` table, else `AttributeError`. A function found on the class comes back bound; one found
on the instance comes back as it is. `C.name` finds slots, class attributes, the class extra table and `__name__`; it does not find instance fields.
The checker records, per program: the method names that are assigned through a class (slots), per-instance function stores, names assigned from outside
(`ck_mark_outside`: new fields with present flags, or class attributes), deleted fields (`ck_mark_deleted`: present flags), and classes reachable by a
computed-name `setattr`/`delattr` (`ck_mark_by_name`: a name table). `globals()[k]` with a constant key forces that one module-level name to a `Value` global
registered with `rt_globals_register`; a computed key forces all of them. The runtime keeps `rt_globals_get/set/has/del` and the `getitem/setitem/contains/delitem`
forms. A name that is assigned nowhere in the program and is an attribute of a builtin type (`real`, `bit_length`, `count`, ...) is rejected when read through
a value of unknown type or with constant-name `hasattr`/`getattr`, because the runtime would report `AttributeError` where CPython finds it on an int, str or list.

## M2.9 Contract design decisions (recorded so they can be revisited)

* **P1 Containers hold `Value` elements and classes hold `Value` fields.** No element-type inference, so no alias analysis is needed and a typed
  container can never be corrupted through an alias. Reading an element gives `Value`. Cost: tag checks and boxing; benefit: correctness by construction.
  For `list[int]`, an unboxed fast path was added later (see "Portable C (plain C11)").
* **P2 Ill-typed operations** are compile errors in ordinary code and run-time `TypeError` in specialised copies (code may be dead for those types).
* **P3/P4 superseded by the annotation-hint rule (round 7).** Annotations are warnings, not runtime checks: a contradicting value warns
  (`[-Wannotation]`) and widens the slot/parameter/return to a tagged `Value`; the program ignores annotations and matches CPython. A
  mypy-clean program has no mismatch and keeps the same generated C. Container element types are checked too: a contradicting
  element warns and widens the container (round 8; see "Warnings"; current gap list: `docs/GAPS.md`).
* **P5 Generator expressions are evaluated eagerly** (as a list) and only as a call argument; the difference from CPython is observable only for a
  generator with side effects consumed by an early-exiting consumer or an erroring one.
  *(Superseded: generator expressions are now fused into their consumer and lazy; see "Generator expressions".)*
* **P6 Inheritance, special methods, decorators, sets, dict comprehensions, tuple unpacking, closures over function locals, `*args`/`**kwargs`, keyword
  arguments to user functions, `global`/`nonlocal` stay rejected** (not in the milestone-2 list; each is a known gap).
* **P7 Memory is never freed** (lists, dicts, instances, strings come from the runtime arena), as the milestone says.
* **P8 Unicode data** (`isprintable`, `upper`, `lower`) comes from tables generated from the installed `python3` (3.15, Unicode 17); CPython 3.12 uses Unicode 15.

## M2.10 What changes from milestone 1

* "Static types only", "the type of a name never changes": an **unannotated** variable may now hold different types and becomes `Num`/`Value`.
* "Untyped parameters are not supported yet": removed (M2.5). Functions are first-class values (M2.6).
* Rejected before, accepted now: classes, lists, dicts, tuples, subscripts, slices, attribute access, comprehensions, lambda, `del` of subscripts and
  attributes, `from typing import Union, Optional`, defaults on parameters, `for` over containers, `isinstance`, `type`, `repr`, `hasattr`/`getattr`/`setattr`.
  The milestone-1 reject tests that expected these to be rejected were updated or moved accordingly.

## M2.11 Rejected constructs of milestone 2

Every one is a compile error `file:line:col: error: <message>`. Reason *spec* = not in the milestone-2 list; *cannot match* = CPython behaviour is not feasible here.

Current list: `docs/GAPS.md`.

* Inheritance and class keywords/metaclasses (spec); `__slots__`, class-body assignments, nested classes, nested functions, decorators and `@staticmethod`
  (spec); special methods other than `__init__` (`__str__`, `__eq__`, `__repr__`, `__len__`, `__getattr__`, ... : spec); `__dict__`, `__class__` and any dunder
  attribute (spec, planned slow path not built); methods used as values and class names used as values (spec); `C.m(...)` through the class; attributes of
  functions; `del C.name`; `a is b` between instances (only `is None` exists).
* *Lifted in milestone 3 (see M3):* sets, dict and set comprehensions, tuple unpacking (assignment, `for`, comprehension targets), starred assignment targets, keyword
  arguments to user functions, non-constant default values. *Still rejected:* starred expressions in displays and calls, `*args`/`**kwargs`, closures over function locals,
  `global`/`nonlocal`, `del x` of a plain name, slice assignment and slice deletion, generator expressions except as the sole argument of `sum`, `list`, `tuple`, `min`,
  `max`, `sorted` (spec).
* Imports other than `from typing import Union, Optional` and plain `import sys` (spec); `Any`, `import typing`, aliases, `*`, relative imports, `from sys import ...`.
* Every `sys` attribute except `argv`, and every use of `sys.argv` that could expose `argv[0]` (see M2.13).
* `abs()`, `int()`, `float()` of a value of unknown type or of a container; `int(s)`/`float(s)` of anything but an ASCII literal (cannot match: Unicode digit rules;
  decided); `min`/`max` of containers; `range` of a bool or float; `len` used as a value; `dict()` (write a display); `type()` other than `type(x).__name__`.

* `globals()` other than `globals()[name]`, `vars`, `locals`, `dir`, `eval`, `exec`, `compile` *(superseded for `eval`, `exec`, and `compile`: see "Dynamic evaluation (`eval`, `exec`, `compile`)")*; `getattr`/`hasattr`/`setattr`/
  `delattr` with a class as first argument; `setattr`/`delattr` on a builtin value; `hasattr`/`getattr` of builtin attribute names (see M2.8).
* Builtin methods: *lifted in milestone 3* for every method the runtime implements (M3.5). Still rejected: `str.encode/format/format_map/maketrans/translate` and
  attributes of builtin types.
* A variable first assigned inside a loop at module level and read earlier in that loop; a declared (annotated, non-`Union`) module variable read through `globals()`.


## M2.12 Known gaps of milestone 2

Constructs that are accepted but can differ from CPython, then constructs rejected because an exact match is not feasible now.

Current list: `docs/GAPS.md`.

* **`%` formatting** (see M2.13): `%d`/`%i`/`%u`/`%o`/`%x`/`%X` of a float whose truncated value is outside int64 prints the big integer as CPython does (F13, "Big ints").
  Error texts and exception classes follow CPython 3.15 (the installed `python3`): positions, argument numbers and keys, required/got counts (`tests/dynamic/format_error_texts.py`, `tests/dynamic/bytes_percent_format.py`).
* **Builtin attributes** (round 5, M2.14): the common builtin str/list/tuple/dict/number methods and attributes now work on a value of unknown type, and the names of the
  rest are rejected when a class of the program also uses them. Remaining: a computed-name `getattr(v, name)` on a builtin receiver, for a name with no implementation,
  aborts with `NotImplementedError`; `hasattr` is exact.
* **Computed-name attribute aborts** (decided in round 6, accepted known gaps, no code change): a computed-name `getattr(v, name)` on a builtin receiver for a name with no
  implementation (`isalpha`, `title`, dunders; also the dict-view route `getattr(d, 'keys')`) aborts with `NotImplementedError`; `setattr(p, <computed>, getattr(o, <computed>))`
  that copies a `__class__` or `__name__` aborts with `NotImplementedError`. `Value ** Value` with a base that cannot be proved non-negative stays a compile error (rule V1).
* **Annotation hints (round 7, replacing the earlier "canopy trusts annotations" P3).** A value that contradicts an annotation now produces the
  default `[-Wannotation]` warning and widens the slot/parameter/return to a tagged `Value` (see "Warnings"), so an accepted program behaves like
  `python3` and never raises a `TypeError` merely because an annotation is wrong. Container element types (`list[int]`, ...) are the remaining gap.
  *(Superseded by round 8: container element types now warn and widen; current list: `docs/GAPS.md`.)*
* **P5**: generator expressions are evaluated eagerly (observable only with side effects and early exit). *(Superseded: they are now fused into their consumer and lazy; see "Generator expressions".)*
* **`sys.argv`** (see M2.13): it cannot be modified (item or slice assignment, `del`, rebinding), `argv[0]` cannot be read, and only literal indices and slices
  from a literal lower bound >= 1 are accepted. CPython allows all of these.
* Complex numbers, non-ASCII `int()`/`float()` strings: unchanged from milestone 1 (big ints: see "Big ints").
* **Error text**: only `<ErrorName>: <message>` on stderr, no traceback; messages follow CPython 3.15 (the installed `python3`), 3.12 wording was not checked
  against a real 3.12. Unicode tables are those of the installed `python3` (Unicode 17), which differ from 3.12's (Unicode 15) for newly assigned code points.
* **Name clash**: a Python local named like a function instance's generated C name (for example `h__1`) could shadow it inside a function that also calls that instance.
* **Dict corner cases** not generated by the differential tests (`copy()`, presizing, `clear()`) are not verified against CPython's resize policy; NaN keys inside containers
  are untested.
* **Memory** is never reclaimed; a string literal boxed as a value allocates a 16-byte header each time.
* **Recursion and nesting**: see M2.14 (stack floor, `rt_nest`) and M2.15. Remaining differences: container nesting stops at 50000 (CPython about 65000), the parser rejects
  expression chains over 8000 levels (CPython about 61000 terms of `+`; M2.15), a constructor costs 2 frames (CPython varies).
* **Milestone 3 gaps** (iterator memory, `enumerate` start near 2**63, lambda defaults, set orders of address-hashed elements, ...): see M3.9.

## M2.13 Round 4: `import sys` with only `sys.argv`, and printf-style `%`

**`sys.argv` (decided: allow `import sys` with only `sys.argv`, a list of str).** Under `python3 f.py a b`, `argv[0]` is the script path as typed; in the binary it is
the executable path, so no accepted form may expose its text. `sys.argv` is therefore not a first-class value. The parent form approves it; any other context is a
compile error that says why. Accepted: `len(sys.argv)`; `sys.argv[k]` with a literal int `k >= 1` (out of range: `IndexError` like a list); `sys.argv[k:]`,
`sys.argv[k:u]`, `sys.argv[k:u:s]` with literal `k >= 1`, `s` absent or a literal `>= 1`, and any `u` (a fresh `list[str]`, usable like any list). Rejected: bare `sys.argv`
(assignment, print, `for`, `in`, call arguments, `+=`), `sys.argv[0]`, negative, non-literal or bool indices, slices that can include index 0, negative, zero or computed
steps, assignment or `del` of `sys.argv` or its items, every other `sys.<attr>` (`path`, `exit`, `version`, `stdout`, ...), `sys` used as a value, rebinding the name `sys`
(assignment, `for`, `def`, parameter, lambda or comprehension variable, class), use before `import sys`, `import sys` outside module level.
Contract: the Attribute node has `d = ATTR_SYS_ARGV`, type `list`; the emitter writes the C atom `rt_argv`. The generated `main` is `int main(int argc, char **argv)` and
calls `rt_init_args(argc, argv)` right after `rt_init()`. Each argument is decoded like CPython's UTF-8 mode: an ill-formed byte becomes a lone surrogate U+DC80..U+DCFF
(surrogateescape), stored as 3 bytes like `chr()`. `argv[0]` is the executable path and is counted by `len`, exactly as `len(sys.argv)` counts it under CPython; no
accepted form can reach its text. Harness convention: an optional `# args: a b 'c d'` line in the leading comment block passes the arguments to both `python3` and the binary.

**`%` formatting (decided: implement it in the runtime).** `rt_str rt_str_format(rt_str fmt, rt_val args)` (`runtime/rt_fmt.inc`, declared in `rt.h`) implements
`str % args` for every case: a static `str` left operand (checker: result `str`, any boxable right operand; emitter: `rt_str_format(l, box(r))`), a `Value` left operand
(`rt_val_mod` formats when the tag is str, otherwise keeps numeric modulo, result type stays `Value`), and `s %= x`. `rt_val_ascii` / `rt_str_ascii` give `ascii()`.
Covered: conversions `d i u o x X e E f F g G c r s a %`; flags `- + space # 0`; width and precision as digits or `*` (taken from the argument tuple; a `*` width of
INT64_MIN wraps like CPython); the length modifiers `h l L`; a tuple as the argument list versus a single value; `%(key)` with a dict, list or range mapping; width and
precision counted in code points; float arguments to `%d` truncate with the 64-bit range check; CPython's scanning order, so a malformed format fails at the same point with
the same exception class and the CPython 3.15 message text (`not all arguments converted during string formatting (required 1, got 2)`, `not enough arguments for format string (got 1)`,
`format argument 2: %d requires a real number, not str`, `unsupported format %y at position N`, `stray % at position N`, `format argument 1: * requires int, not str`, `format requires a mapping, not tuple`, `KeyError`;
`tests/dynamic/format_error_texts.py` compares 90 of them, str and bytes, with python3 3.15.3).
No `%` form is rejected any more; the `NotImplementedError` path is removed.

## M2.14 Round 5: audit of runtime fallbacks

Every runtime fallback that fails where CPython would run the program was audited to prove it unreachable, match CPython, or reject at
compile time, with tests. Unresolved edge cases remain tracked in `docs/GAPS.md`.

* **`**` on values (rule V1).** A `Value ** Value` can be complex in CPython (negative base, fractional exponent). `ck_dyn_pow_ok` accepts it only when the exponent
  is statically an int/bool/Num without a float tag or a literal whole number, or the base is a non-negative literal, `abs()`/`len()` or a provably non-negative int.
  Other forms are compile errors. `rt_val_pow` keeps its abort as a defence. Deliberate cost: `xs[0] ** xs[1]` with an unprovable base is rejected.
* **Dict views (rule V2).** `d.keys()/values()/items()` have the checker type `TY_VIEW` (id 12, kind `Value`, so the emitter is unchanged). A view is accepted only where it is
  consumed: iterable of `for`/comprehension, `list tuple sum min max len str repr bool print`, `in`, `==`/`!=`, a truth test, an expression statement, or assignment to a
  plain name that only ever holds views. `==`/`!=` follow CPython: keys() and items() views compare like sets against a set, a frozenset or another keys/items view (either order),
  values() views compare by identity only, and a view never equals a list, tuple, dict or None. Set operators, ordering, storing in a container or field, passing or returning, `or`/ternary and annotations are rejected for a view the checker
  knows the type of. A view that comes out of a `Value` (a bound `keys`/`items`/`values` read through a Value receiver or a computed `getattr(d, 'keys')`, then called) is not known to the checker, so `rt_val.inc` implements `| & - ^` and
  `< <= > >=` for it with CPython's results and set order (`view_binop`, `view_order`; a values() view has none, and `set |= view` rebinds to a new set); there is no abort left for views.
* **`int()`/`float()` of str.** Only an ASCII `Str_Lit` argument is accepted and converted at compile time of the call (`rt_str_to_int/float`); `rt_val_to_int/float` are
  never emitted. `int()/float()/abs()` of a `Value` inside specialised copies and lambdas is now a compile error (`ck_unsupported`), the same as in ordinary code.
* **Builtin methods on values (`rt_meth.inc`, `rt_dunder.inc`).** A method call on a `Value` dispatches on the tag; implemented names match CPython (list sort follows
  CPython 3.15 run detection, exact for NaN under 64 elements). `hasattr` is exact for every dunder. Names with no implementation (`isalpha`, `title`, `format`, `encode`,
  `hex`, `translate`, ...) are rejected at compile time when a class of the program also defines or uses the name (the only way a Value receiver could meet it), for
  method calls and constant-name `getattr/hasattr`. The abort `method X.Y is not supported` stays for a computed name.
* **`__class__`, `__name__`, `__qualname__`, `__module__`, `__dict__` assignment.** Every constant form (`o.__class__ = X`, `setattr/getattr/hasattr/delattr(o, '__class__', ...)`,
  also through a Value receiver) is rejected; classes are not values, so no accepted program can name a class to assign. Assigning a non-class value through a computed name
  gives CPython's `TypeError`. Assigning a class or a str through `setattr(p, <computed>, getattr(o, <computed>))` still aborts (a mutable class name or a class change
  would touch every static layout); recorded as question 1.
* **Field delete (`rt_val_delattr`).** Unreachable without a present flag: every delete path (`del o.f`, `del v.f`, `delattr(v, 'f')` through a Value, a computed
  `delattr` which sets `all_flags`) makes the checker give the field a flag, and fields only come from stores the fixpoint already sees. The runtime check stays.
* **`globals()`.** Keys that are str go to the module slots as before; any other hashable key lives in `g_extra`, a plain runtime dict, with `KeyError`/`TypeError` as CPython.
  Classes are registered at their class statement (`rt_globals_register_class`) so `globals()['C']` returns the class and a store to a class name is rejected.
  `__name__`, `__package__` and `__spec__` return the script values; a module variable that was never assigned raises `KeyError`. Rejected: statically non-str keys,
  `in`, `del`, `+=`, a constant `globals()['sys']`.
* **P3 (Value into a declared slot; historical, superseded in round 7).** Every unbox goes through `em_unbox` (`rt_val_as_*`, `cls_<C>_cast`, `em_check_num`);
  the round-6 decision kept runtime tag checks for a `Value` stored into a declared slot, after a first prototype of widening every slot was rejected for
  changing 39/652 generated programs and not terminating on 34/352 fuzz programs. Round 7 replaced that rule: the warning plan marks mismatched or
  unprovable slots/parameters/returns and only those widen to `Value` (`ck_value_vars`, `ck_value_params`, `ck_value_rets`); `-Wannotation` warns and
  accepted programs match `python3`. The truthful unbox path remains only where the plan proves the value fits (a mypy-clean program keeps its C).
* **Recursion and stack.** `rt_enter` also compares the stack pointer to `rt_stack_floor`, and start-up raises the soft stack limit to at most 64 MB, so a function with a
  big frame raises `RecursionError` instead of segfaulting. Container-walk recursion (`==`, ordering, `repr`, `hash`) uses a separate counter `rt_nest` with limit
  `RT_NEST_LIMIT` = 50000. Constructors and generator expressions call `rt_enter/rt_leave` for the frames CPython counts (constructor: 2).
* **Checker and emitter.** `assert False`/`assert 0` ends a typed function's flow (no "missing return"). `em_cond` folds a chain of `not` into one condition, because about
  900 nested `not` crashed clang on the generated C.
* **Tests.** Per-site tests live in `tests/dynamic/` and `tests/reject/` (including `tests/dynamic/dyn_value_arith.py`).

## M2.15 Round 6: the expression nesting limit

`P_MAX_NESTING` (parser) is 8000. The parser counts one level per link of a chain: each operator of a left-associative chain (`+ - * / // % << >> & | ^`), each operand of an
`and`/`or` chain, each unary operator, each `**` and each `if`/`else` link of a conditional expression, and each trailer (`.name`, `(...)`, `[...]`, so a method call is two);
an expression deeper than the limit is a compile error ("expression is nested too deeply"). Comparison chains are one flat node and have no limit; nested parentheses and
brackets stop at 200 in the lexer, as in CPython. The checker and emitter recurse once per level, so `main` calls `raise_stack_limit` first (soft stack limit to 64 MB or the
hard limit; the main thread's stack grows on demand, as in `rt.c`).

The limit holds only because the emitted C stays flat for every chain form. clang stops at 2048 nested brackets and GCC's memory grows with the number of temporaries, so:

* `em_compare` writes a comparison chain as `do { ...; if (!r) break; r = <next link>; ... } while (0);`, not one nested `if` per link.
* `em_if_exp` writes a chain of `a if c1 else b if c2 else d` whose links have the outer type as `do { if (c1) { r = a; break; } if (c2) { r = b; break; } r = d; } while (0);`.
  Links of another type, and a single link, keep the old nested form.
* `em_bool_op` extends the left operand's result temp in place when that operand is an `and`/`or` of the same type (and not in condition position), so a chain of N operands
  has one result temp, not N. `em_cond` already folded `not` chains.

Why 8000: with the limit at 100000 every chain form (about 50, module level and in a function) built with clang and matched `python3` up to 10000. GCC 14 `-O2` in a 2 GB container
compiled a `v and v and ...` chain of 9250 tagged-value terms inside a function and was killed at 9500, so the limit leaves a margin below that. The tests
are generated by `tests/run_tests.py` (`chain_*` in `dynamic`, `chain_unary_ternary` in `runtime`, `nest_over_*` in `reject`).

## M3 Milestone 3 (Tier 1): unpacking, iterators, typed methods, f-strings, keyword arguments, sets

Six features, built and audited together. The test harness, the Linux GCC check and the sanitizer run are in M3.10.

### M3.1 New files

* `src/iterfn.odin`: checker and emitter of `enumerate`, `zip`, `reversed`, `sorted`, `min/max(key=)` and the unpacked-`for` fast path. `runtime/rt_iterfn.inc`: their runtime.
* `src/typed_methods.odin`: per-type tables of the methods implemented on `str`, `list`, `dict`, `tuple` (and their result types). Runtime: `rt_str_call_method`,
  `rt_val_call_method`, `rt_list_sort_kw`; `runtime/unicode_tables.h` is generated by `tools/gen_unicode_tables.py`.
* `src/fstring_parse.odin` (f-string splitting), `src/fstring.odin` (`format` builtin: `ck_format_call`, `em_format_call`); `runtime/rt_format.inc`, included at the end of
  `rt_fmt.inc` (port of CPython's `formatter_unicode.c`).
* `src/callbind.odin`, `src/callbind_emit.odin`, `src/callbind_defaults.odin`: keyword-argument binder, call plans, hoisted defaults (their header comments are the contract).
* `runtime/rt_set.inc`: sets (port of CPython's `setobject.c`). `runtime/rt_unpack.inc`: `rt_unpack`.
* Fuzzers (not run by `run_tests.py`): `tests/fuzz_sets.py`, `tests/fuzz_format.py` (with `tests/fmt_driver.c`), `tests/fuzz_methods.py`.

### M3.2 Tuple unpacking

The parser desugars every tuple or list target into plain statements, so the checker and emitter see only names, subscripts and calls (comment above `p_hidden_id` in
`src/parser.odin`). `a, b = x, y` becomes hidden temporaries; any other right side, a starred target or a `for` target becomes `u = __canopy_unpack(x, n, star)` followed by
`target_k = u[k]` (`rt_unpack`: CPython's ValueError and TypeError texts). A `for` target becomes a hidden loop variable and the unpack as the first body statement; a comprehension
target becomes single-name clauses over one-element lists, so the count check runs when the element is bound. Targets may be names, fields, subscripts, nested and starred.

Fast path (`emi_for_unpacked`, `rt_iter_next_n`): a `for` statement over `enumerate(...)` or `zip(...)` whose first body statement is exactly the parser's unpack of the hidden
target with the count the iterator yields (2, or the number of `zip` arguments) and no star, builds no tuple and no unpack list. The iterator writes the parts into one list
that every step reuses, and the body copies the items out. Any other shape (a starred target, another count, a comprehension) takes the ordinary path.

### M3.3 Iterator model (rule V2)

`enumerate`, `zip` and `reversed` are `Builtin` kinds with no value tag and no checker type (the call node keeps `builtin` set and type `TY_INVALID`, like a `range` call). The checker
accepts them only in `ck_iterable`: the iterable of `for` and comprehension clauses, an argument of `enumerate`/`zip`, and the eager consumers `list`, `tuple`, `sum`, `min`,
`max`, `sorted`. In any other position (stored, printed, passed, returned, in an if-expression) it is a compile error "only supported where an iterable is consumed ... (rule V2)",
as for dict views (M2.14). Generator-expression arguments of `enumerate`/`zip` and `reversed(enumerate(...))` are rejected. The element type is `Value` (tuples for `enumerate`
and `zip`). Where laziness is observable (a `for` that appends to the list it iterates) the runtime iterators are live like CPython's: `rt_iter` has kinds `RT_IT_ENUM`, `ZIP`,
`REV_LIST`, `REV_TUPLE`, `REV_RANGE`, `REV_DICT`, reached through `rt_iter_next` -> `rt_iter_next_ext`. `zip(strict=True)` and `enumerate(start=)` follow CPython.

### M3.4 sorted and key=

`sorted(xs, key=, reverse=)` returns a list and shares `rt_list_sort_kw` with `list.sort`: keys computed once, an index array sorted with the existing stable CPython-style sort,
`reverse=True` as reverse-sort-reverse, `ValueError: list modified during sort`. `min`/`max(key=, default=)` keep the first of equal keys. `key=` takes a lambda or one of
`len abs str repr bool` (`rt_key_builtin`); other builtins are not first-class values.

### M3.5 Typed method calls

A method call on a receiver of static type `str`, `list`, `dict` or `tuple` is accepted when the table in `typed_methods.odin` lists it, with a precise result type
(`s.split()` is a `list`, `s.find(x)` an `int`, `d.get(k)` a `Value`). The emitter boxes the arguments and calls `rt_str_call_method` (the `str` receiver is not boxed) or
`rt_val_call_method`, then unboxes the result with a run-time tag check. Keywords are mapped to positions at compile time. The same methods are allowed on a receiver of unknown
type when no class defines the name (a wrong receiver is a run-time `AttributeError`). The `is*`, `title`, `capitalize`, `swapcase`, `casefold` methods use tables generated from
the installed `python3` (unicodedata 17.0.0); lone surrogates are not covered by tables. Argument-count and argument-type error texts are CPython 3.15's.

### M3.6 f-strings and `format`

The lexer produces one String token per f-string. The parser (`fstring_parse.odin`) splits it into literal pieces and replacement fields, lexes each field's source slice
(`lex(src, begin, in_field)`: field mode behaves like an open bracket, token offsets stay absolute), and desugars to `Binary .Add` of `Str_Lit` pieces and calls of the hidden
builtin `<format>(value, spec, conv)` (conv 0 none, 1 `!r`, 2 `!s`, 3 `!a`). The `=` form emits the field's source text as a literal. The user builtin `format(value, spec='')` is the
same `Builtin.Format`. `rt_val_format` implements CPython's format-spec mini-language for every tag; float digits for `e f` come from printf, and `g` and the empty type are laid out
from exact `%e` digits because macOS `%g` keeps a trailing zero after a rounding tie. Instances get the object default (`str(x)`; canopy has no `__format__`). `str.format` is not implemented.

### M3.7 Keyword arguments and defaults

`Node.f` on a Call holds the bound-argument plan, or the TypeError text when `Node_Flag.Bad_Arity` is set. `ck_bind` mirrors CPython's `initialize_locals` order (keywords, too many positionals,
missing positionals, missing keyword-only). Arguments are lowered left to right (positional, then keywords as written) before any conversion; an omitted argument is a per-call-site copy of
the default. A keyword-only parameter is a `Param_Default` word with `c = 1`; `param_npos` counts positional parameters only. A non-constant default is replaced by a hidden global
`__canopy_dN`, assigned once before the statement holding the `def` (before the class statement for methods). A lambda with a non-constant default at module level outside any loop, `while` header,
comprehension or lambda body is hoisted the same way. In those places the default stays in the lambda expression (`p_hoist_default`; a comprehension takes back the defaults its lambdas hoisted,
`p_unhoist_lambdas`; only a loop of a class body is still a compile error) and `cv_lc_lift_lambda` makes a def and a `__canopy_closure` call. Inside a function the default is not hoisted: the lambda is a closure and its defaults are evaluated each time it is
created (`cv_lift_params`). Wrong argument counts are run-time `TypeError`s. *(Superseded: `*args`, `**kwargs`, call-site `*xs`/`**d` (also after a keyword
argument; positional operands are evaluated before the keyword values, as in CPython), `{**d}` in dict displays and keywords through function values now work;
star arguments in a call of a builtin function are still a compile error except `print`.)*

### M3.8 Sets

`TY_SET` (id 13) is a `Value`-kind type; the boxed value has tag `RT_T_SET`, `v.st` points at `rt_set {fill, used, mask, table, hash, finger, frozen}` and `frozen` marks frozensets. A set
comprehension is `List_Comp` with `c = 1`, a dict comprehension `c = 2` with a key/value tuple; `Set_Display` is its own node.

**Iteration order matches CPython** because `rt_set.inc` replicates `setobject.c`: 9 linear probes, perturb shift 5, resize at `fill*5 >= mask*3`, growth to `used*4` (`used*2` above 50000),
presizing in merge and update, the intersection, difference and symmetric-difference strategies, the pop finger, and dummy entries (CPython 3.15 reuses the *last* dummy slot it passes while
inserting; found by differential testing). Hashes of int (modulo 2**61-1, -1 hashes to -2), float, bool, None, tuple (xxHash-based) and frozenset follow CPython and match under any seed.

**Decision: str hashes.** CPython randomises str hashes per run, so a printed set of strs has no fixed order. canopy's str hash is CPython's siphash13 with a zero key over the PEP 393
canonical buffer (1, 2 or 4 bytes per code point, little endian), which is what `python3` does under `PYTHONHASHSEED=0`. So canopy matches CPython for str elements only when CPython runs with
`PYTHONHASHSEED=0`. The harness runs the oracle that way (`run_cpython` in `tests/run_tests.py`, `tests/fuzz_sets.py`, and the GCC and sanitizer drivers). Verification: on python3
3.15.3 ten of ten str hashes computed with the variable set matched, and several str-set orders matched. Display construction follows CPython: three or more constants form a frozenset constant merged into a
new set, except the iterable of a comprehension, which is an ordinary display. Errors use CPython 3.15's text (`cannot use 'list' as a set element (unhashable type: 'list')`).

### M3.9 Known gaps of milestone 3

Current list: `docs/GAPS.md`.

* **Memory.** Nothing is freed. An `enumerate`/`zip` item in a `for` whose first statement unpacks it costs nothing (M3.2); `for p in enumerate(xs)`, comprehensions and eager consumers still allocate one
  tuple per item (about 48 bytes: 1,000,000 items peaked at 99.9 MB against 51.7 MB with the fast path and 53.6 MB for python3). Each typed method call boxes its `str` arguments (16 bytes of arena, never freed)
  and dispatches by `strcmp`.
* `sorted` with 64 or more elements of mixed or NaN items could fail on a different pair than CPython (fuzz found none).
* `key=int`, `key=float`, `key=ord`, `key=chr` are rejected (builtins are not values); `enumerate(iterable=...)` is rejected.
* Keyword defaults: a default that uses a name defined later is a compile error instead of a `NameError`; a conditional `def` called outside its branch names the hidden variable in its `NameError`;
  user names starting with `__canopy_d` are rejected.
* Sets: `isinstance(x, set)`, `{*x}`, `s.method` as a value and ordering comparisons or set operators on dict views are rejected; instances, functions and NaN hash by address (NaN hashes to 0), so their set order cannot match CPython;
  a display of three or more identifier-like str constants is rebuilt by CPython when a member is already interned (interning state is not modelled), and displays of about 30 or more constants showed rare
  differences that were not isolated.
* f-strings and `format`: width and precision accept ASCII digits only; width above 2**31 is a `MemoryError`; an error message containing a NUL from the spec is cut at the NUL; a result that is a lone surrogate
  cannot be printed. Some PEP 701 forms (same-quote reuse inside a field) are avoided in committed `.py` test files for compatibility with pre-3.12 Python parsers.
* Typed methods: `l.sort(len)` and `xs.sort(key=len)` are rejected; `d.update(a=1)` is rejected; `str.encode/format/format_map/maketrans/translate` are rejected.

### M3.10 Checks

`python3 tests/run_tests.py` is the full suite. The Linux check builds every program of `tests/run`, `tests/dynamic` and `tests/codon_gap` with GCC 14 in Docker
(`docker run --rm --memory=2g --pids-limit=256`, `-std=c11 -Wall -Wextra -Werror -O2`) and compares stdout and exit code with `PYTHONHASHSEED=0 python3`; the sanitizer run does the same with
`-fsanitize=address,undefined -fno-sanitize-recover=all` (leak detection off: memory is never freed by design). GCC 14 found one error the host compiler did not, a `-Wtype-limits` comparison in `fs_double`.

# M4 Milestone 4: imports and `math` (`random` was removed again, see "The stdlib rule")

**Import forms.** At module level canopy accepts `import m`, `import m as n`, `from m import a, b as c` and
`from m import *` for the built-in module `math` and for user modules (`mymod.py` next to the main
file). `import sys` (only `sys.argv`, M2.13) and `from typing import Union, Optional` keep their earlier rules.
Other modules (`os`, `time`, `json`, ...), relative imports, packages/dotted names, `import a, b`, imports inside a
function or nested block, and circular imports are compile errors (the missing-module error names the module; see
`docs/GAPS.md`). `math.*` functions may only be called directly (not used as values) and unsupported names are
compile errors. `import random`, like any module canopy cannot compile, is the compile error
`module 'random' is not supported` (see "The stdlib rule" below and `docs/GAPS.md`).

**The stdlib rule.** canopy compiles Python. The standard library comes from compiling
CPython's own `.py` files unmodified; only the parts that are native C in CPython (`Modules/*.c`, `Objects/*.c`,
`Python/*.c`) are written in C here, as a small core under `runtime/`. Rewriting stdlib Python in C is ruled out:
a port forks the library and has to be maintained by hand, and counts as a failure. `math` is C in CPython
(`Modules/mathmodule.c`, `Modules/mathintegermodule.c`), so `runtime/rt_math.inc` is a native core and stays.
`random` is Python (`Lib/random.py`) on top of the C core `_random` (`Modules/_randommodule.c`: the Mersenne Twister,
`seed`, `random`, `getrandbits`, `getstate`, `setstate`). The first version of this milestone rewrote
`Lib/random.py` in C (`runtime/rt_random.inc`); that was removed, together with every compiler path for it.
`import random` and `from random import ...` now compile CPython's own `Lib/random.py` unmodified, with its import
closure (`os`, `posixpath`, `genericpath`, `abc`, `_collections_abc`, `operator`, `bisect`), on the native cores
`_random`, `_sha2` (for `seed(str)`), `_abc`, `_bisect`, `_operator` (`index`), `posix`, `itertools`, `sys`, `errno`,
`builtins` and `_weakref`; the programs are in `tests/run` and `tests/dynamic` and are compared with python3.
A `random.py` next to the main file is an ordinary user module (the script directory comes first, as in CPython).

**Precisely:** everything the stdlib does at run time comes only from compiling CPython's own `.py` files, plus native cores for the parts that are C in CPython. The compiler may read annotations itself at compile time, as mypy does, so the checker's handling of `typing`'s `Union`/`Optional` (M2.1) is allowed. Run-time use of typing objects (for example `print(Optional[int])` or `t = Union[int, str]`) stays a compile error until `Lib/typing.py` compiles.

**Resolution and module semantics (`src/modules_load.odin`).** The driver parses the main file as before, then
`load_user_modules_and_flatten` scans its top-level imports and recursively loads user modules from the main
file's directory (`<dir>/<name>.py`). The script directory is searched first, so a user `math.py`
there shadows the built-in module, as in CPython. Every module is lexed/parsed with the same stages; declarations
from all modules share the one AST. A per-module prefix (`__canopy_m<T>_`, `<T>` a tag taken from the module's name) mangles every module-level name of an
imported module (globals, functions, classes, imported aliases); `__name__` in an imported module is rewritten to
its module-name string literal, and `mymod.name` / `mymod.name = v` / `mymod.f(...)` are rewritten to the target
module's mangled global, function or class name. Every module's top-level statements are expanded in place at the
first import that reaches it (each module once, in import order); chained imports therefore run in dependency
order. `from mymod import f` for a function or class aliases the target's mangled name; for a module global it
creates a separate global in the importer and emits an assignment copy at the import statement, so later
`mymod.x = v` changes the module's global but not the imported name (and the reverse). `from mymod import *` binds
every public top-level function, class and global of the target.

The checker/emitter then see one flat module. Each source file has a `Source_Unit` in `common.odin` with its
path, base offset in the combined `source` and module name; `line_col`, `path_at`, errors and warnings map
positions to the right file and line. Because module statements are reordered into execution order, the
module-level execution-order rule compares the index of each top-level statement in the flattened list
(`ck_top_order` / `ck_order_pos`), not raw byte offsets. Imported classes keep their Python `display_name` for
`type(x).__name__`, class descriptors and diagnostics while their C identifiers use the mangled name. The main
file's statements/C output are unchanged when no user module is imported.

**`math` (`runtime/rt_math.inc`).** The runtime is a port of CPython's `Modules/mathmodule.c` and
`Modules/mathintegermodule.c`: constants `pi`, `e`, `tau`, `inf`, `nan` (`rt_math_const`); `sqrt`, `floor`, `ceil`,
`trunc`, `fabs`, `pow`, `exp`, `log` (1/2 args), `log2`, `log10`, `sin`, `cos`, `tan`, `asin`, `acos`, `atan`,
`atan2`, `hypot`, `degrees`, `radians`, `isnan`, `isinf`, `isfinite`, `isclose`, `copysign`, `fmod`, `modf`, `gcd`,
`lcm`, `isqrt`, `factorial`, `comb`, `perm`, `prod`, `fsum`, `dist`. Error texts and special cases follow CPython
3.15 (including the int-argument `loghelper` wording); `math_1`/`math_2`/`pow` domain and range rules,
`is_error`, `loghelper`, the `fsum` partial-sums algorithm and `vector_norm` (DoubleLength with `fma`) for
`hypot`/`dist` are ported from `mathmodule.c`; `gcd`/`lcm`/`isqrt`/`factorial`/`comb`/`perm` use 64-bit
arithmetic and raise the decided `OverflowError` when a result exceeds int64. Arguments are passed as boxed
`rt_val` values and converted with CPython's type-error texts. Compiler support is in `src/modules.odin` (imports,
call binding, argument evaluation left to right, keyword defaults); `math` functions are direct runtime calls, not
first-class values.

**Tests.** `tests/run` has the math programs and `err_math_*` error programs, `tests/multi/<name>/main.py` the
multi-file programs (compared with `python3 main.py` run in that directory), `tests/reject/import_random.py` and
`import_random_from.py` the random rejections, and `tests/fuzz_math.py` the differential fuzzer for `math`
(it was `fuzz_math_random.py` before the random half was removed).

**Known gaps added by milestone 4** are recorded in `docs/GAPS.md` (`random` not supported, math functions as
values, circular imports (F7 added packages, dotted and relative imports; a missing module is a run-time `ModuleNotFoundError`), imported-module
`globals()`/metadata and `from mymod import f` aliasing semantics).

# F7 imports (`src/modules_load.odin`)

F7 replaces the M4 loader (one flat list of top-level imports) with a loader that finds every import statement in the program, resolves it, and
rewrites the program into the single flat module the checker already understands. The checker and emitter are unchanged.

* **Search path.** CPython `sys.path` order (`ld_find_top`, `ld_find_sub`): (1) the main file's folder (`ld_root_dir`), (2) repeatable CLI `--path DIR`
  directories in order (`parse_args`), (3) `PYTHONPATH` existing directories (`ld_env_paths`, `:`-separated on POSIX / `;`-separated on Windows),
  (4) CPython's `Lib/` (`$CANOPY_LIB`, else standard Python 3.15 paths probed via `bisect.py`, else active `python3`), and (5) `site-packages` discovered
  lazily from `VIRTUAL_ENV` (respecting `pyvenv.cfg` `include-system-site-packages`) and the active `python3` interpreter (`ld_site_dirs`), with simple
  `.pth` directory-line expansion (`ld_expand_pth`, ignoring blank lines, `#` comments, and `import ...` lines). For each name: `name/__init__.py`
  (a package), `name.py`, compiled C extensions (`name.so`, `name.*.so`, `name.pyd`, `name.*.pyd`), then PEP 420 implicit namespace packages
  (accumulating portions across all search paths; regular packages, modules, and extensions at any tier beat namespace directories). `import a.b.c`, `import a as x`, `import a, b`, `from a import b as c`, `from a import *` (honours a literal `__all__`;
  otherwise every name not starting with `_`), relative imports (`from . import x`, `from .m import y`, `from .. import z`), `__package__`, and module
  `__getattr__` (PEP 562) are resolved here. `from pkg import name` takes `name` from the package's own body, then from its `__getattr__`, and loads the
  submodule `pkg/name.py` only when neither has it.
* **Phases.** (1) *scan*: parse the main file, find every import site (also in `if`, `try`, loops and functions), load the modules they name, and
  repeat for the functions that can be reached (name-based: a function is reached when its name or a method name is used in reachable code). Imports in
  unreached functions are never looked up. (2) *compute*: for each module, the names it exports (functions, classes, globals, names it imported),
  and what each import statement binds. (3) *rewrite*: a module body is expanded in place at its first fixed-place import or becomes an init function
  (`src/modules_dyn.odin`, below), names are mangled `__canopy_m<T>_<name>` (`<T>` is `ld_tag`, a tag of the module's name, so it does not change when another module is added), `m.name` becomes the mangled global, and `m.name` of a module with
  `__getattr__` becomes a call of it.
* **Where a module body runs** (`src/modules_dyn.odin`). CPython runs a module body once, at the first import that executes. A module whose body is only
  definitions and constants (*inert*) is hoisted to the start of the program, so a function or a conditional block may import it. Any other module is
  expanded in place when its first import is at a fixed place of the flat program (an unconditional statement of the main module or of a module that
  itself runs in place); later imports of it do nothing. When the first import met is inside a function, an `if`, a loop or an `except` block, or inside
  another module that runs this way, the body becomes the function `__canopy_init_m<T>()` with a started flag `__canopy_started_m<T>`: the flag is
  tested and set before the body runs (so an import from inside the body sees the partly run module), each assignment target of the body is marked
  `Global_Target`, a placeholder `x = None` declares each module variable, and every import of the module is a call of the init function, which does
  nothing from the second call on. The placeholders and the init function are emitted before the module's definitions, and the warnings pass treats a
  global-target assignment as a store to the module variable (so a module function reading it is not warned about the placeholder).
  The annotation of a module-level `x: T = v` is kept in `ld_dyn_annotation` (the checker sees a plain assignment) and `w_collect_annotations` declares the
  module variable with it, so `-Wannotation` warns for these modules as for the ones that run in place (`tests/multi/dyn_module_annotations`); a bare `x: T`
  is dropped. The whole body runs inside `try: ... except BaseException:` whose handler clears the started flag (and the bound flags, below) and raises
  again: CPython removes a module whose body raised from `sys.modules`, so the next import runs the body again.
* **Errors at run time.** A module that does not exist is `ModuleNotFoundError: No module named 'x'` raised where the import runs, so
  `try: import x / except ImportError:` works; a relative import in the main file is `ImportError: attempted relative import with no known parent package`;
  `from m import name` of a missing name is `ImportError`, also when `m.__getattr__` raises `AttributeError`.
* **Native modules.** `sys`, `typing`, `math` and the native cores in `NATIVE_MODULES` (`src/native.odin`) stay statements of the checker; the loader only moves
  them to the top of the program and gives them module-unique names when needed. A `math.py` next to the main file wins over `math`. The `_bisect` core
  (`runtime/rt_core_bisect.inc`) implements `bisect_left`, `bisect_right`, `insort_left` and `insort_right` with CPython's argument handling and error
  texts; `Lib/bisect.py` is compiled unmodified and its `from _bisect import *` takes the C functions (`from <core> import *` in an imported module binds
  the module's mangled names).
* **C modules without a core and on-disk C extensions** (`LD_C_MODULES`, `LD_GUARDED_C_WRAPPERS`, `.so`/`.pyd`): an unguarded import (or any import in
  the main file or its sibling script-directory modules, where a fallback could print something else than python3) is a compile error naming the C module
  or C extension. Inside a CPython `Lib/` module or a third-party package loaded from `--path`, `PYTHONPATH`, or `site-packages`, an import under
  `try ... except ImportError` (including `ModuleNotFoundError` and handler tuples containing `ImportError`) raises `ModuleNotFoundError` at run time
  and takes the `except` branch instead, pruning unreachable statements after the failed import in the `try` body and dropping the `else:` clause. When
  such a guarded import resolves to a third-party package on disk (such as `numpy` or `gmpy2`) whose top-level import tree hits an unguarded C module or
  `.so`/`.pyd` extension, `ld_load_guarded` rolls back the speculative modules and fails that import site with `ModuleNotFoundError` so the caller's
  `except` branch runs cleanly.
* **Circular imports.** A module is registered before its body runs (its placeholders exist first and the started flag is set before the body), so an
  `import a` inside a cycle sees the partly run module, and `a.name` defined further down the body reads it after the cycle unwinds
  (`tests/multi/circular_import`). A `from a import X` of a name `a` has not defined yet raises `ImportError` with python3 3.15.3's text:
  `cannot import name 'X' from 'a' (consider renaming '<path>' if it has the same name as a library you intended to import)` for a top-level module in
  the script directory (`ld_partial_text`), and `cannot import name 'X' from partially initialized module 'pkg.a' (most likely due to a circular import) (<path>)`
  otherwise (`tests/multi/circular_import_error`). A read `a.name` of a module that is still running raises `AttributeError` with python3 3.15.3's text
  (`ld_attr_text`: `module 'a' has no attribute 'name' (consider renaming '<path>' ...)` for a script-directory module, `partially initialized module 'a' from
  '<path>' has no attribute 'name' (most likely due to a circular import)` otherwise): `rw_attr_unbound` decides at compile time, for a module level read in a
  module that runs in place inside the one it reads, that the name is not bound yet, and the read becomes a call of a helper function that raises
  (`ld_unbound_read`; its two unreachable `return`s of different types let the call stand wherever the read stood). `getattr(a, "name", d)`, `getattr(a, "name")`
  and `hasattr(a, "name")` with a literal name are decided the same way (`rw_module_getattr`), and `a.f(args)` raises before the arguments run
  (`tests/multi/circular_partial_attr`). A cycle through modules that run at the first import that executes (the order is decided at run time) keeps a flag
  `__canopy_bound_m<T>_<name>` for each module variable of a module that is in a cycle: false before the body, set to true right after the statement of the body
  that binds the name. `from a import x` of such a module is `if flag: pass else: raise ImportError(...)`, `a.x` is `x if flag else <the AttributeError>`,
  `hasattr(a, "x")` is the flag (`rw_attr_check`, `ld_import_check`, `rw_checked_attr`; `tests/multi/circular_dynamic_import`, `circular_dynamic_import_error`).
  It is still a compile error (`tests/multi/reject_circular_dynamic`) when the module that is read runs in place (its statements are emitted before the flags
  could be known) and when the name is a function or a class (the definitions are lifted out of the body); a function that reads a name of a module that is
  still running and is called meanwhile is the checker's `not definitely assigned` error (`tests/multi/reject_circular_function_read`). `random` stays blocked by name
  until `Lib/random.py` compiles.
* **`collections` and `sys.modules`.** Not part of F7. `collections/__init__.py` assigns `sys.modules['collections.abc']`; that belongs to the native `sys`
  core, and `import collections` fails earlier on `lazy from ... import` (F12).
* **Tests.** `tests/multi/` `func_imports`, `func_import_effectful`, `func_import_effectful_call`, `cond_imports`, `cond_first_import`, `pkg_relative`,
  `module_getattr`, `import_order`, `import_errors_runtime`, `circular_import`, `circular_import_error`, `circular_partial_attr`, `circular_dynamic_import`,
  `circular_dynamic_import_error`, `dyn_module_annotations`, `import_error_paths` (the absolute, symlink-resolved path of the module file in the
  `ImportError` for a missing name: `ld_missing_name_text`, which uses the partly-run wording for a module that imports itself), `bisect_lib` (CPython's own `Lib/bisect.py` on
  the `_bisect` core, with the error texts and argument handling), the third-party search-path and C-extension fallback tests (`search-path-cli`,
  `search-path-pythonpath`, `search-path-pth`, `search-path-namespace`, `search-path-precedence`, `search-path-cache`, `third-party-c-fallback`,
  `third-party-ext-fallback`, `third-party-ext-reject`, `third-party-mpmath-patterns`), and the rejections `reject_c_module`, `reject_c_module_fallback`, `reject_circular_dynamic`;
  the former reject tests of imports that now work are in `tests/dynamic/`.

# M5 Milestone 5: exceptions and the class core


**Exceptions.** The parser has `Try` (a = body, b = `Except_Handler` nodes, c = else list, d = finally list), `Except_Handler` and `Raise` (a = exception expression, b = `from` cause, a `None_Lit` for `from None`).
`except E as e:` puts `e = __canopy_exc()` first in the handler body. Forms: bare `except:`, a class, a tuple of classes (also through a variable), `as` names, `else`, `finally`, bare `raise`,
`raise E`, `raise E(...)`, `raise ... from ...`, `raise ... from None`, `return`/`break`/`continue` leaving a `try` or `finally`.

*Emitted code.* A `try` with handlers is `rt_try t; rt_try_push(&t); if (RT_SETJMP(t.jb) == 0) { body; rt_try_pop(&t); else-body } else { rt_val volatile ex = rt_try_caught(&t); handler chain }`.
The chain tests each clause with `rt_exc_match(ex, cls)`; no match is `rt_raise_again(ex)`. A handler runs between `rt_handler_enter` / `rt_handler_exit`, which keep the handled-exception stack that bare `raise`
and `__context__` read. A `finally` wraps the whole statement in a second frame; an exception, or a `break`/`continue`/`return` that leaves the region, records a pending action in `fs<N>` (the return value in `fr<N>`)
and jumps to the finally body, which then repeats the action. `raise` is `longjmp` to the innermost frame, so a function or loop that does not execute a `try` pays nothing. A function that contains a `try`
declares its locals and parameters `volatile` (the C rule for variables that live across `setjmp`), and so are the caught exception, the emitted temporaries (`tN`, except `rt_iter` iterators, which are passed by address), the loop counter
and the value a `finally` keeps for `return`: GCC 14's `-Wclobbered` reported each of them under `-Werror` in the Docker check (`tests/run/exc_flow.py`, `tests/dynamic/exc_chain_attrs.py` and the fuzz programs).
The same holds for module-level code that contains a `try` (`main`). Functions without a `try` emit the same C as before.
*Built-in hierarchy.* `RT_EXC_LIST` in `runtime/rt.h` lists every built-in exception class with its base (`BaseException` is the root, as in CPython 3.15); each is a `rt_class` named `rt_exc_<Name>` in
`runtime/rt_exc.inc`, an instance is a `struct rt_exc` (`args`, `__cause__`, `__context__`, `__suppress_context__`, `__traceback__`), and `BaseException.__init__/__str__/__repr__/with_traceback` are the class slots. These are
C in CPython too, which is why they are runtime C and not compiled Python (the stdlib rule). `OSError(errno, message)` aborts with `NotImplementedError` (CPython picks the subclass from errno and changes `str()`).
*Uncaught.* The program prints `Name: message` (CPython's last traceback line; a user class prints without a module because it lives in `__main__`) to stderr and exits 1; frames and the chained-exception text are not printed.

**Class core.** A class is *static* (the pre-milestone-5 machinery: a C struct of typed fields, direct calls) unless it is a *hierarchy class* (`Class_Info.dyn`): it has base classes, is a base class, uses `super()`, defines a
special method other than `__init__`, defines a method that the program reads as a value (`g = a.f`, `Leaf.who`) or calls through the class (`A.f(a, 1)`, `ck_class_hierarchy`). An instance of a hierarchy class has the static type
`Value` and no struct fields: its attributes live in the instance's extra table (`hdr.extra`), its methods are registered in the class slots when the `class` statement runs (`rt_class_define`), and every call is dispatched by name
at run time along the C3 method resolution order (`class_compute_mro` in `runtime/rt_name_cls.inc`; a conflicting order is CPython's `TypeError: Cannot create a consistent method resolution order (MRO) for bases X, Y`).
`C(args)` is `rt_val_call(rt_val_class(&cls_C_desc))`: allocate, then the first `__init__` along the MRO. Zero-argument `super()` is `Method.Super_Call` / the `ATTR_SUPER` flag, resolved against the class the method was
written in. Class attributes are `rt_cattr`s (shadowed by an instance attribute of the same name); `__mro__` and `__bases__` include `object`. Special methods are found through the slots by the generic operations in
`runtime/rt_val.inc` (`==`, `<`, `+`, `len`, `bool`, `in`, `[]`, `iter`/`next`, call, `str`/`repr`, hash) with CPython's reflected-operand rules (`NotImplemented`, subclass-first, the reflected comparison is tried for operands of
one class too: `rt_obj_cmp`). `type(x)` is the class value (`<class 'int'>` for built-in types, `<class '__main__.C'>` for user classes), builtin type classes can be called through a value with zero or one argument (`key=int`),
`a is b` is identity for objects, classes, lists, dicts, sets, functions and bools; when an operand may hold an int, float, str or tuple (a static int, float, str, tuple or `Num`, or any `Value`) it is a compile error, because CPython's answer depends on its object caching (`ck_identity_check`), unless both sides are the same variable or one side is a literal that CPython always caches (an int from -5 to 1024 in CPython 3.15.3, `''`, `()`; `ck_identity_fixed_literal`). Keyword arguments on dynamic calls go through `rt_call_kw` with `rt_func.pnames/defaults` (CPython's `TypeError` texts); a keyword-only
parameter cannot be passed through a value, so a method of a hierarchy class may not have one (compile error). Static classes keep working unchanged, and their names can be read as class values.

**Run-time fallbacks that used to abort (closed after the first M5 report).** Every `NotImplementedError` abort that CPython would not raise was checked: `OSError(errno, strerror[, filename[, winerror[, filename2]]])` now follows `oserror_new` / `oserror_init` / `OSError_str` (subclass from the errno table, `errno`, `strerror`, `filename`, `filename2`, `characters_written`, `args`, `[Errno N] msg: 'file'`; the extras live in the instance table `ntab` because a user subclass's struct starts with `struct rt_exc`; `runtime/rt_exc.inc`). `rt_val_is` has no abort, but the checker only lets `is` / `is not` reach it when CPython's answer does not depend on how an int, float, str or tuple was built. `ck_identity_check` records every link that the static types leave open (static types decide the same variable, `ck_identity_never`, the literals CPython always caches, `ck_identity_fixed_literal`: an int from -5 to 1024 in CPython 3.15.3, `''`, `()`, and a class, builtin type, function, `type(x)`, `x.__class__`, constructor call or lambda, `ck_identity_object_name`), and `ck_identity_resolve` (`src/identity.odin`) decides them at the end of `check()`: it runs a whole-program, flow-insensitive analysis (`id_run`) that gives every expression three-plus bits (`id_av`: the value may be an int, float, str or tuple; its elements may be, up to four levels down) by following variables, parameters (the arguments of every call that can reach them, `id_bind`), returns, attribute names and container elements (one global value for everything stored by mutation), and anything it does not understand is "may hold". The operator is rejected only when both operands may hold such a value; when at most one does, the answer is exact, because an object is never the same object as an int and two objects compare by identity (`rt_val_is` compares allocations); the emitter answers `x is x` (a variable) true and statically different types false. A builtin type called through a class value (`f = int`, `f("10", 2)`, `type_construct_*` in `runtime/rt_call.inc`) takes CPython's argument rules and `TypeError` texts, `int(str, base)` follows `PyLong_FromString`, and `int()` / `float()` of a str accept Unicode digits and spaces like `_PyUnicode_TransformDecimalAndSpaceToASCII`. Dict views held in a `Value` support `|`, `&`, `-`, `^` and `< <= > >=` with CPython's algorithms and set order (`view_binop`, `view_order` in `runtime/rt_val.inc`; a keys view is copied from its dict, two items views take `^` by their own walk); values views have none, and `set |= view` rebinds to a new set. `globals()[<constant>]` is decided by the checker (`ck_globals_module_attr`): `__doc__` becomes the module docstring as a constant (`ck_clean_doc`: CPython 3.13's indentation rule) or `None`, `__file__`, `__loader__` and `__builtins__` and stores to module attributes are compile errors, and `__cached__` is the `KeyError` of a script's globals. A call of a `Value` with three arguments is a compile error in a program where `type` can reach a value (`ck_meta_flow`, `ck_value_calls3`, `ck_meta_check`), because it could be `type(name, bases, dict)`; the refusal is not narrowed to callees that may hold the metaclass, because that needs a second analysis of class objects. Aborts that stay are listed in `docs/GAPS.md`: `globals()` with a computed key that names a module attribute or a class.

**Measured cost of the milestone for code that does not raise.** `bench/`: the generated C of 7 of the 9 programs is byte-identical to the previous compiler's; the other two differ only in the class descriptor initialiser
(`NULL, 0, NULL, 0, 0` appended for `bases`/`mro`/`is_exc`) and a renamed local.

**Tests.** `tests/run/exc_flow.py`, `try_stmt.py`, `m5_*.py`, `cls_*.py`, `err_exc_*.py`; `tests/dynamic/cls_dyn_*.py`, `exc_chain_attrs.py`, `cls_method_values_untyped.py`; `tests/runtime_errors/exc_uncaught_*.py` (exit code and last stderr
line); `tests/reject/cls_kwonly_in_hierarchy.py`; the differential fuzzer `tests/fuzz_exceptions.py`.

## Big ints

Arbitrary-precision integers matching CPython semantics, with a fast path for values that fit in 64 bits (F13). The runtime part is
`runtime/rt_big.inc`, its API is the "big ints" block of `runtime/rt.h`.

* **Representation.** In dynamic 8-byte NaN-boxed `rt_val` slots, signed 48-bit ints `[-2**47, 2**47 - 1]` live inline as `RT_T_INT`, while ints
  outside 48 bits live in a GC-managed `rt_big` (tag `RT_T_BIG`, allocated from the atomic Pool 1): sign and magnitude in 32-bit limbs, least
  significant first (limbs are 32 bits so that a limb product plus carries fits `uint64_t`; plain C11 has no 128-bit type).
* **Static type (`rt_pint`).** Decoupled from 8-byte `rt_val`: an `int` slot, parameter, result or temp is a register-passed 16-byte pair
  `typedef struct { rt_int i; rt_big *big; } rt_pint;`. When `big == NULL`, `i` holds a full 64-bit signed `int64_t` in `[INT64_MIN, INT64_MAX]`
  with zero 48-bit NaN-box pack/unpack overhead and zero allocation; `big != NULL` only for values strictly outside `int64`. A `bool` stays
  `rt_bool` and converts with `rt_pi((rt_int)b)`; conversions to/from dynamic values use `rt_pint_to_val` and `rt_val_to_pint`. Where C needs a
  machine integer, the emitter converts: `rt_idx` for an index (a big one is `IndexError: cannot fit 'int' into an index-sized integer`),
  `rt_icount` for a repeat count, `chr` arguments (`OverflowError` with the same text), `rt_isl` for a slice bound or step (clamped to +-2**62,
  as CPython clamps to its ssize_t).
* **Fast path.** `rt_iadd`, `rt_isub`, `rt_imul`, `rt_ifloordiv`, `rt_imod`, the shifts, the bit operations and the comparisons are `static inline`: when
  `((uintptr_t)a.big | (uintptr_t)b.big) == 0` both are 64-bit and the checked 64-bit arithmetic of milestone 1 runs; an overflow, or a big operand,
  calls `rt_big_*`. Homogeneous integer lists (`RT_LIST_INT`, storing unboxed `int64_t` elements in `u.i`) also accelerate `for x in xs: acc += x`
  loops via `em_for_list_int_sum` (`src/emitter.odin`) -> `rt_list_sum_i64` (`runtime/rt.h`), as well as `min`/`max`, equality, ordering, and
  `list` methods. In a
  function with more than 400 temps the emitter writes the plain-function twins (`rt_iadd_o` ...) and a never-taken `if (rt_blk) { rt_blk = 0; }` every 64
  temps: a chain of 8000 inlined `x + x` was one basic block and the C compiler's instruction selection took 7.7 s for it, against 0.7 s with the branches.
* **Literals.** The parser keeps a literal beyond int64 as `Int_Lit` with `Big_Lit`; hex, octal and binary text is converted to decimal. The emitter
  builds the value once with `rt_big_lit(RT_STR("..."))` (no digit limit: it is source text, not `int(str)`).
* **Algorithms.** Schoolbook multiplication, Knuth's algorithm D for division, `**` by squaring, two's complement semantics for `& | ^ ~ >> <<` of
  negative values; `str()` and `int(str)` are O(n^2) and refuse more than 4300 digits (CPython's default `sys.get_int_max_str_digits()`, fixed here; hex,
  octal and binary have no limit). int to float rounds half to even and raises `OverflowError: int too large to convert to float`; `int / int` is
  correctly rounded (`OverflowError: integer division result too large for a float`); comparing an int with a float is exact.
* **Hash.** `hash(big)` is CPython's (the value modulo 2**61 - 1 with its sign, -1 becomes -2); a float with an integral value beyond int64 hashes like the
  int, so `{2**100: 1}[2.0**100]` finds the key, and dict and set order match CPython.
* **math.** `factorial`, `comb`, `perm`, `gcd`, `lcm`, `isqrt`, `floor`, `ceil` and `trunc` return and accept big ints; `log`, `log2` and `log10` of a big
  int use its binary exponent when it is beyond the double range (`math.log(10**400)` is `921.0340371976182`).
* **Formatting.** `str`, `repr`, `%d %i %u %o %x %X`, `format()` specs (`d b o x X n`, `,` and `_` grouping, width, sign, `#`, `e f g` through the float
  conversion) and f-strings accept big ints; `%d` of a float beyond int64 prints the exact integer.
* **Methods.** `bit_length` and `bit_count` work for every int; `to_bytes` and `from_bytes` belong to F4 (`rt_int_to_bytes` in `rt_bytes.inc` handles
  `RT_T_BIG`).
* **`range()`.** The arguments of `range` are `rt_pint`s: an `int`, a `bool` converted with `rt_pi`, or a `Value`/`Num` converted by `rt_range_arg` (`TypeError` for anything but an int). A `for` loop and a comprehension keep the three in locals `ta`, `tb`, `tc` with `rt_rng_len` (the length, `2**64 - 1` when larger) and a flag `big` (a bound or the step is beyond int64). Without `big` item `k` is `rt_pi(rt_range_at(ta, tc, k))` as before; with it `rt_rng_big_at` (`ta + k * tc` in big ints). A loop that tests `big` on every item hides from the C compiler that the loop variable is a plain int, which measured +60% on a loop of one operation, so `em_loop_close` (`em_version_range_loop`) writes a small innermost loop (at most 3000 bytes of C, no label, no other range loop inside) twice, `if (big) { ... } else { ... }`, substituting the item text; any other loop is the one loop with the per-item test. `list`, `tuple`, `set`, `sum`, `min`, `max`, `sorted`, `any`, `all` take a range value from `rt_val_rangep` and `enumerate`, `zip`, `reversed` an iterator from `rt_range_iterp` / `rt_iter_reversed_rangep`: the plain call when all three arguments fit, else `rt_val_range_big` / `RT_IT_RANGE_BIG`. A range whose length is more than 2**63 - 1 (or a bound or step beyond int64) is a lazy `struct rt_range` (`big` non-NULL, the three as `rt_val` ints, `len` saturated at 2**64 - 1; `rt_val_range_lazy`) and every operation on it (`in`, indexing, slicing, `==`, `hash`, `repr`, `count`, `index`, `reversed`, iteration as a `longrange_iterator`) is computed in big ints as CPython's `rangeobject.c` does (`range_item_pint`, `range_slice_pint`, `range_search`). `len()` of one, and `list`, `sorted`, `[*r]`, `f(*r)` and `extend` of one (CPython asks for the length hint, `list_hint_check`), are `OverflowError: Python int too large to convert to C ssize_t`, as `list(range(2 ** 64))` in CPython; `tuple`, `set`, `sum`, `min` and `max` just iterate.
* **Known gaps.** `docs/GAPS.md`: a range of more than 2**63 - 1 items held as a value, speed and memory of big numbers, and the fixed 4300-digit limit.

## Road to the stdlib (milestone series, decided)

The goal is to compile CPython 3.15's own `Lib/random.py` unmodified, then other stdlib files. The rule from M4 stays: the
stdlib comes from compiling CPython's `.py` files; only parts that are C inside CPython (built-in exception types, `_random`,
`itertools`, `math`, ...) are written in C in `runtime/`. Porting stdlib Python to C is a failure.

The stdlib roadmap is structured as a **series of milestones ordered by what each feature group unlocks, each with its own tests compared against `python3`**:

1. **F1 exceptions + F5 class core** (one piece of work: exceptions are classes, `except ValueError` needs the hierarchy). Done (milestone 5, see "M5").
2. F7 imports (function-level, conditional, relative, packages, a `Lib` search path). Done, see "F7 imports" after M4.
3. F11 misc syntax (`for/while else`, `del name`, slice assignment, walrus, `match`, `...`, `@`, `str.format()`, `is` between objects, ...).
4. F2 star-args and signatures.
5. F3 other builtins (`map iter next callable hash id ...`; `any` and `all` are done, see "Generator expressions").
6. F10 metaclass and `__slots__`.
7. F8 closures (nested `def`, `nonlocal`, `global`). Done, see "Closures, cells, decorators and descriptors".
8. F4 bytes type.
9. F6 decorators (`property`, `classmethod`, `staticmethod`, `wraps`, ...). Function decorators, `property`, `classmethod` and `staticmethod` are done, see "Closures, cells, decorators and descriptors"; class decorators and `functools.wraps` are not.
10. F9 generators and `with`: real generator objects for the generator expressions that cannot be fused (see "Generator expressions"), and generator functions.
11. F12 async and `lazy import` syntax.
12. F13 ints beyond int64. Done, see "Big ints".

Native cores (`_random`, `itertools`, `errno`, `sys` beyond `argv`, `builtins`, `posix`, `_weakref`) are added in
parallel when a milestone needs them; "Native cores" below says how they are built.

### Native cores

A native core is a module that is C in CPython, written in plain C11 under `runtime/rt_core*.inc` (the registry and `rt_native_module` /
`rt_native_attr` are in `runtime/rt_core.inc`). A module that is Python in CPython is never written here (the stdlib rule). A native module is an
instance of the class `module` whose attributes live in the instance table, so `import m` is `rt_native_module("m")` and `m.x` is
`rt_native_attr("m", "x")`; explicit `from m import a` is rewritten before the checker runs into `a = m.a` with `rt_native_import_name`, which
raises `ImportError: cannot import name 'a' from 'm' (unknown location)` like CPython, in place, so a `try:` / `except ImportError:` around it
works (`native_desugar_block` in `src/native.odin`), while `from m import *` emits `rt_native_import_star_name` so OS-specific platform constants absent on the target OS (such as `termios.ONOEOT` or `_socket.AF_LINK` on Linux) are skipped cleanly instead of raising `ImportError`. The compiler lists all 48 native modules, their star-import names, the method names of their
classes and their underscore attributes (`hidden`) in `NATIVE_MODULES` (`src/native.odin`); it does not check an attribute name, the runtime
raises AttributeError. The only compile-time use of the lists for a name is os.py's `_exists("name")`, which is false for a name that a
`from <native module> import name` of the module left unbound (not in the star names or `hidden`).

A native class is an `rt_class` with slots (`__init__`, `__iter__`, `__next__`, ...) whose thunks take `(rt_val *args, int64_t n)`; an iterator
of `itertools` is one, and `for`, `list()` and `sum()` drive it through `__iter__` / `__next__` raising StopIteration. A program class may derive from
a native class listed in `NATIVE_BASES` (11 entries: `_random.Random`, `_io.{_IOBase,_RawIOBase,_BufferedIOBase,_TextIOBase}`, `_thread._local`, `_collections.{deque,defaultdict}`, `_ast.AST`, `_socket.socket`, and `_ssl._SSLContext`): the instance struct of the subclass reserves the bytes of the native struct right
after the `rt_obj` header (`unsigned char native_base[...]`), the class lists the C descriptor among its bases, and `super().seed(x)` reaches C.

`sys` is both: `sys.argv` keeps the compile-time rules of milestone 2 (`ck_sys_attr`), every other attribute in `SYS_NATIVE_ATTRS` is read from the
native module (`runtime/rt_core_sys.inc`), whose values are those of the python3 that runs the tests.

Design choices for this series:

* **Target Lib.** CPython 3.15's `Lib/` (the machine's `python3`, 3.15.3). `lazy import` is parsed (F12, see "Generators, `with` and coroutines (F9, F12)").
* **Imports inside functions (F7).** canopy compiles only the modules imported inside functions the program can actually reach.
  A reachable import of a module canopy cannot compile is a compile error (built in F7, see "F7 imports"; `docs/GAPS.md`).
* **Ints (F13).** Done: ints are arbitrary precision like CPython, with a fast path for values that fit in 64 bits (see "Big ints"), which replaces the 64-bit
  `OverflowError: integer result does not fit in 64 bits` rule; remaining gaps are in `docs/GAPS.md`.

## Generator expressions
## Closures, cells, decorators and descriptors (F8, F6)

## Generators, `with` and coroutines (F9, F12)

Built in `src/gen.odin` (emission of a generator `def`), `src/genexpval.odin` (generator expressions as values), `src/withstmt.odin` (`with`), `src/asyncstmt.odin` (`async def`, `async for`, `async with`) and `runtime/rt_gen.inc` (the generator objects, `iter`/`next`, the iterator values of `enumerate`/`zip`/`reversed`, coroutines).

**Implementation choice: a heap frame and a resume switch, in plain C11.** The two ways to suspend a function in standard C are a separate C stack (`ucontext`, assembly, or `setjmp`/`longjmp` tricks, none of which is portable C11) and a function that stores its state in a heap frame and re-enters through a `switch` on a saved position. canopy uses the second, because the portable-C rule (see "Portable C") forbids the first and because a generator then costs one allocation (through the memory API) and no stack. A generator `def` `f` is emitted as a struct `gf_<f>` that embeds the runtime's `rt_gen` header, followed by one field per parameter and local; a static resume function that begins with `switch (fr->g.pc)` jumping to the labels `gl<k>` after each `yield`; and a factory function with the signature of `f` that fills the frame and returns the generator object. The locals of the body are `#define`d to `(fr->py_x)` inside the resume function, so the body is the ordinary emitted code. `yield v` stores `*out`, saves the position, leaves the runtime's handler frame (`rt_leave`) and returns 1; the resume function returns 0 when the body ends.

**Yield inside `try`, `except` and `finally`.** The runtime's `try` frames use `setjmp`, which does not survive a return, so before a yield the emitter pops the open `rt_try` frames (`emg_pops`), and the resume switch re-enters through the label of the `try` (`gtr<id>`), pushes the frames again and dispatches to the saved label. A yield in an `except` block or a `finally` block re-enters through `gh<lab>` / `gfb<id>`; the C locals that those blocks hold (the caught exception, the "handled" flag, the pending finally action) are saved in frame fields before the yield and restored after it (`Em_Gen.saves` / `restores`). Placeholder comments (`/*GENSWITCH*/`, `/*GENLABEL id*/`, `/*GENDISPATCH id*/`, ...) are written while the body is emitted and patched by `emg_finish`, when every yield of the function is known.

**Temporaries.** An expression with a `yield` inside it (`f(a) + (yield 1)`, `[f(x), (yield 2)]`) keeps its C temporaries in frame fields (`fr->gx<N>`) because a C local does not survive the return. The parser marks such a `def` (a parenthesised `yield`, or any `await`) in `gen_nested`, keyed by the function's name because the checker copies defs per argument-type combination.

**The objects.** A generator is an instance of the native class `generator` (`coroutine` and `async_generator` for the other two kinds), driven by `gen_run`, which swaps the "exception being handled" state in and out per generator, turns a `StopIteration` that escapes the body into `RuntimeError` (PEP 479) with the text of its kind, and implements `send`, `throw`, `close`, the already-running error (`generator already executing`) and the exhausted cases. `yield from` is a loop in the emitter over `rt_gen_yield_from`, which forwards `send`/`throw`/`close` to a generator and uses `__next__` for any other iterable and returns the `StopIteration` value. Every consumer (`for`, comprehensions, `list`, `sum`, `sorted`, `zip`, `next`, star-unpacking) reaches a generator through `__iter__`/`__next__` like any user iterator.

**Generator expressions as values.** The parser rewrites a generator expression that is not the sole argument of a fused consumer (see "Generator expressions") into a call of a hoisted generator `def` named `<genexpr>`, whose outermost iterable is evaluated at the call site as in CPython. The fused consumers keep their loop, so the fast path of `sum`, `min`, `max`, `any`, `all`, `list`, `tuple`, `set`, `frozenset` and `sorted` is unchanged. A generator expression that cannot be hoisted (in a class body or a `lambda`) is a compile error (`docs/GAPS.md`).

**Iterator values.** `iter(x)`, `enumerate(...)`, `zip(...)` and `reversed(...)` are real iterator objects (`rt_iterwrap` classes) when they are used as values, and keep their fused loops when they are the iterable of a `for` or of a fused consumer. `next(it)` and `next(it, default)` are the hidden calls `rt_next_builtin`.

**`with`.** `with a as x, b as y: body` is desugared in the parser (`p_with_stmts`) into the CPython sequence: look up `__enter__` and `__exit__` on the type first (`TypeError: '<T>' object does not support the context manager protocol (missed __exit__ method)` as in 3.15), call `__enter__`, run the body in a `try` whose `except BaseException` calls `__exit__(type, value, tb)` and re-raises unless it returns a true value, and call `__exit__(None, None, None)` on normal exit, `return`, `break` and `continue`. Several items nest; the parenthesised form is recognised by scanning to the matching `)` followed by `:`. Because it is a desugaring of statements, `with` inside a generator needs nothing more than the handler support above.

**Coroutines (F12).** `async def` is a generator `def` with the flag Coroutine; `await x` is `yield from` over `rt_await_iter(x)` (a coroutine, or the iterator returned by `__await__`), so a value yielded by the innermost `await` reaches the caller of `send()`. `async with` and `async for` are desugared like `with` through the hidden `__canopy_with_aenter/aexit` and `__canopy_aiter/anext` calls. In an async generator `yield v` hands `rt_agen_wrap(v)` to the driver, which is how `__anext__`/`asend`/`athrow`/`aclose` (an `rt_aw` awaitable that steps the frame) tell a yielded value from an awaited one. canopy has no event loop; a program drives a coroutine with `send()`.

**`lazy import` (F12).** The parser accepts `lazy import` and `lazy from ... import` (PEP 810, Python 3.15) and flags the import. The F7 loader (`rw_site`) accepts a lazy import of a module whose body has no import-time effect (`ld_inert`; it is hoisted like every import, so running it early cannot be observed) and rejects any other module at compile time, because canopy runs a module body at its import statement and has no deferred module initialisation (`docs/GAPS.md`).

**Gating.** The hidden calls of this section (`__canopy_yield`, `__canopy_iter`, `__canopy_with_enter`, ...) are registered in `CK_NEW_BUILTINS` only when the parser interned them, so a program that does not use generators, `with` or `async` gets the same generated C as before this milestone.

Built in `src/closures.odin` (closure conversion), `src/decorators.odin` (decorator desugaring) and `runtime/rt_descr.inc` (descriptors), with hooks in the parser, the checker, the emitter and `runtime/rt_{name_cls,inst,call,ic}.inc`. Later work (F9 generators, F10 metaclasses, F12 async) builds on this representation, so it is written down here.

**Closure conversion.** `closure_convert()` runs at the end of `parse()`, on the tree of each source file, before module flattening and the checker. It rewrites nested `def`, capturing lambdas, `nonlocal` and `global` into constructs the checker and the emitter already know, so no later stage sees a free variable. A variable of a function is captured when a nested function or lambda reads it, or assigns it through `nonlocal`. A captured variable is copied **by value** into the closure when it cannot change after the nested function can see it (a parameter that is never assigned, or a local with one binding, a plain top-level `x = e` of the function before the first statement that creates a capturing function; so `self` stays a plain parameter). Every other captured variable (assigned again, assigned by `nonlocal`, bound by a `def`) lives in a **cell**, a one-item list made by `__canopy_cell()` that holds `RT_T_DUMMY` while the variable is unbound; the owner keeps it in the hidden local `__canopy_cl_<name>`, a read is `__canopy_cell_get(cell, "<f|l>name")` (`NameError` for a free variable and `UnboundLocalError` for a local, with CPython's texts) and a write is `cell[0] = v`.

**Closure representation.** A nested `def` is **lifted** to a module-level function `__canopy_fn<N>_<name>` whose first parameter is the environment `__canopy_env`, a tuple with one cell or value for each free name; its first statements bind the free names back to locals. The `def` statement becomes `name = __canopy_closure(fn, (env...), (defaults...), "qualname")`, which evaluates the defaults once per execution of the `def`, as CPython does. At run time `rt_closure_new` copies the `rt_func` record of the lifted function, sets `has_env` and `env`, and drops the environment parameter from `nparams`, `pnames` and the signature (`rt_sig.inc`, F2), so arity checks, `TypeError` texts and keyword binding see the function the program wrote; `invoke_func` prepends the environment when it calls the function. `__name__` and `__qualname__` read `outer.<locals>.inner` as in CPython. Hidden names start with `__canopy_`; warnings skip them (`w_hidden`) and `display_name` and `display_qual` map them back to source names in messages.

**`global`.** `global x` is removed and the assignments to `x` in that scope carry `Node_Flag.Global_Target`; the checker (`ck_declare_local`, `ck_target`) then does not declare a local, and `ck_copy_node` keeps the flag when it copies a function for another argument-type combination. Module renaming of imported modules (`rw_target_names`) skips such targets. A `global` that would create a module name that no module-level statement assigns is a compile error (`undefined name`), see `docs/GAPS.md`.

**Decorators.** The parser desugars `@d def f` into the hidden def `__canopy_deco…` followed by `f = d(hidden)`; the decorator expressions are evaluated top to bottom and applied bottom to top as CPython does (an expression that is not a name goes through a hidden temporary). In a class body `@property`, `@x.setter`, `@x.getter`, `@x.deleter`, `@classmethod` and `@staticmethod` become class-body assignments of descriptors that `p_class_attrs` moves behind the class as `C.name = ...`; a class-body `x = property(getx)` gets the same treatment, and the class gets `Node_Flag.Decorated`. A **class with a descriptor member is a hierarchy class** (`dyn`, `ck_class_hierarchy`): its instances are `Value`s and attribute access goes through the run-time `attr_lookup`, which applies descriptors. A **class decorator** makes the class a class created at run time (next section): `p_parse_class` hands the decorators to `p_rt_class`, which applies them to the class value, bottom to top, and binds the result to the class name.

### Classes created at run time (F10)

**Which class is which.** A class statement of the **static kind** is the class of milestones 4 and 5 (`classes[]`, direct calls, fixed fields). `p_parse_class` keeps it only for a module-level class (not in a function, a block or a class body) with no keywords, no decorators, bases that are all classes of the static kind seen earlier in the same file, `object` or a built-in exception, no `class` statement in the body, no `__slots__`, `__init_subclass__`, `__class_getitem__`, `__set_name__`, `__instancecheck__` or `__subclasscheck__` in the body, no `if`, `for`, `while`, `try`, `with`, `assert`, `raise`, `del`, `global` or `nonlocal` directly in the body, and in a file that does not mention `__set_name__`. Every other class statement is a **class created at run time** (including classes deriving from builtin payload types such as `list`, `dict`, `tuple`, `str`, `int`, `float`, `set`, `frozenset`, `bytes`, `bytearray`, and metaclasses defining `__prepare__`).

**Desugaring** (`src/rtclass.odin`, parser time). `class K(B, kw=v): body` evaluates bases and keyword arguments once, calls `__canopy_prepare(meta, "K", bases, **kw)` (`rt_cls_prepare` in `runtime/rt_cls.inc`) to compute the winning metaclass across `meta` and `bases` and invoke `winner.__prepare__("K", bases, **kw)` (defaulting to `type.__prepare__`, which returns `{}`), runs the hidden body def `__canopy_cbody<N>_K(__canopy_ns<N>)` against that prepared namespace mapping, and assigns `K = winner("K", bases, ns, **kw)`; decorators wrap the result. Class-body assignments, `def`s, nested `class`es, `del`, augmented assignments and walrus expressions (`:=`, via `__canopy_ns_set` / `rt_cls_ns_set`) read, write and delete directly through the prepared mapping (`ns["name"]`), so custom `dict` subclasses such as `enum._EnumDict` receive every `__setitem__`/`__getitem__`/`__delitem__` in order. Unqualified reads inside `__canopy_cbody<N>_K` check the namespace first (`rt_cls_ns_try` / `rt_cls_ns_req`) and fall back to enclosing/global/builtin bindings (CPython `LOAD_NAME`); names declared `global` or `nonlocal` stay direct; an `import` in a class body remains a compile error. The body writes `__module__`, `__qualname__` (updated by `rtc_add_qualname` to `f.<locals>.K` / `Outer.Inner`), `__firstlineno__` (the line of the class statement or its first decorator), optional `__doc__`, the body entries, and `__static_attributes__` (sorted attributes assigned through a method's first parameter). A zero-argument `super()` in a method reads the hidden variable `__canopy_cls<N>_K` (CPython's `__class__` cell), which exists only when the body uses `super()`. A file that mentions `__set_name__` or `__dict__` makes every class statement of the file a run-time class (`p_file_has_set_name`).

**The run-time classes** (`runtime/rt_cls.inc`). `cls_new` makes a class record with `rt_alloc`. `cls_fill_namespace` completes the namespace with what `type.__new__` adds, in CPython's order (`__module__` when the body did not set it, `__dict__` and `__weakref__` unless the first base provides them, the member descriptors of `__slots__`, then `__doc__`), and the namespace goes to the class's `extra` name table as an `rt_dict` flagged `proxy` (a `mappingproxy`: the program's stores and deletes through it raise `TypeError`, the runtime changes it with `dict_set_raw` and `dict_delete_raw`); `C.__dict__` is that dict, so it is live, in insertion order, and `print` and `repr` write `mappingproxy({...})` (`str` without the wrapper). `__init_subclass__` and `__class_getitem__` become classmethods; the `__qualname__` entry is moved to the record (`qual`, so that it is not inherited) and a metaclass other than `type` to `meta`; then `__set_name__` runs for the attributes in namespace order and the `__init_subclass__` of the next class on the mro. `cls_winner` picks the most derived metaclass, `cls_meta_call` runs a metaclass's `__new__` and `__init__`, `cls_construct_hook` a metaclass `__call__` or a user `__new__`, `cls_meta_attr` finds attributes on the metaclass, and `type.__new__`, `type.__init__` and `type.__call__` are native function values so that `super()` in a metaclass method reaches them. `cls_check_hook` calls `__instancecheck__` and `__subclasscheck__` of the metaclass from `rt_f3_isinstance` and `rt_issubclass`. `cls_slots_deny` refuses an attribute of an instance whose classes on the mro all list `__slots__` without `__dict__` (the text of `no_dict_fail`). `cls_dict_snapshot` still builds the `C.__dict__` copy of a class of the static kind. The assignment of `__name__`, `__qualname__` and `__class__` (to a metaclass) of a class is `rt_val_setattr`; `__bases__` is not implemented. `cls_live` says that a class of this kind exists, so a program without one pays one load in the hooks. `ck_runtime_classes` makes every class of the program a hierarchy class (`dyn`) when the program has a class created at run time, a three-argument `type(...)` call, or may read `__dict__` of an instance (`ck_reads_instance_dict`), so that run-time classes can derive from any class of the program. A class created at run time cannot derive from a builtin type; an instance of a class with `__slots__` keeps its attributes in the same table as any other instance and the table only accepts the slot names.

**The `__dict__` of an instance** (`runtime/rt_obj.inc`). The attribute table of an instance (`ntab`, keyed by interned names) has a dict mode: `obj_dict` makes the `rt_dict` the table, from then on `ntab_find`, `ntab_put` and `ntab_del` read and write that dict, so a store through `o.__dict__` is an attribute and an attribute is a key, in CPython's insertion order (`seq` records the order of the first store when the dict is made from a table); `o.__dict__ = d` (`obj_dict_assign`) and `o.__class__ = C2` (`obj_class_swap`, only for the same layout) are assignments of the record. The fields of a class of the static kind (struct members with present flags) are not in the table, so a program that may read an instance `__dict__` makes every class a hierarchy class, whose attributes are all in the table. An instance of `OSError` or `StopIteration` keeps the attributes of its C side (`errno`, `strerror`, `value`, ...) in the same table (`obj_hidden_attrs`, `obj_hidden_name`), which are not part of its `__dict__`, so it answers a copy; so does an instance read with a computed name whose class has fields (`cls_has_fields`).

**The attributes `object` provides** (`obj_native_attr`, `cls_builtin_attr`, `runtime/rt_cls.inc`). When attribute lookup on an instance or class finds no user override for `object` dunders (`__eq__`, `__ne__`, `__lt__`, `__le__`, `__gt__`, `__ge__`, `__hash__`, `__repr__`, `__str__`, `__init__`, `__format__`, `__setattr__`, `__delattr__`, `__getattribute__`, `__subclasshook__`, `__init_subclass__`, `__reduce__`, `__reduce_ex__`, `__getstate__`, `__sizeof__`, `__dir__`, `__new__`), the runtime returns the corresponding native `ond_*` / `cls_fn_*` function (with CPython's argument-count rules, including `object.__init__` ignoring extra arguments when a custom `__new__` is defined).

**The `is` analysis.** `src/identity.odin` takes the read of a hidden class variable (`__canopy_cls*`, a name a class statement binds) and the call of such a name as "not an int, float, str or tuple", so that `C1 is C2` and `One() is One()` compile (docs/GAPS.md, group 1).

**Descriptors** (`runtime/rt_descr.inc`, `runtime/rt_obj.inc`). `property` (positional and keyword `fget`/`fset`/`fdel`/`doc`), `classmethod` and `staticmethod` are builtin classes whose instances live as class attributes. `descr_get` applies them to a read: `property` calls `fget` (a data descriptor: `descr_set` and `descr_del` call `fset` and `fdel` from `rt_val_setattr` and `rt_val_delattr`, ahead of the instance dictionary), `classmethod` binds the class, `staticmethod` gives back the function (and is itself callable, as in CPython 3.10 and later). User-defined descriptor classes implementing `__get__`, `__set__` and `__delete__` (such as `types.DynamicClassAttribute` and `enum.property`) are dispatched on class and instance attribute reads, writes and deletes, and instance `__getattr__`/`__setattr__`/`__delattr__` hooks are invoked when defined on the class. Standalone C builtin functions carrying `RT_FUNC_NOBIND` (such as `_operator.add`) do not bind `self` when stored as class attributes.

**How the next milestones build on it.**

* **F9 generators and F12 async.** A generator or coroutine function is lowered like a nested `def` in which *every* local is in a cell: the frame is the environment tuple of the lifted resume function, which is `__canopy_closure`d with the frame and keeps its program counter in a cell. `cv_modes` is the place to force cells for all locals of such a scope; the lifting, the qualnames and the `Global_Target` handling need no change. The fused generator-expression loops stay the fast path.
* **F10 metaclasses and class decorators.** `metaclass=` and `@deco class C` need a class to be a value: the `dyn` class record of a decorated class already is one at run time (`rt_class`), so a class statement becomes `C = __canopy_class(...)` plus the application of the decorators, and the `.Decorated` flag becomes the general rule for such classes. The attribute protocol of `rt_descr.inc` is the one a metaclass `__getattribute__`/`__set_name__` hook should extend; `__set_name__` is only imitated today (property errors use the class-body name).
* **`functools.wraps`.** Needs a live function `__dict__` (`__wrapped__`, `__doc__`, `__module__`, `__qualname__`, `__annotations__` are copied with `setattr`/`getattr` of dunder names), keyword arguments through a function value, and a native `partial` (`_functools`). None of them exist yet; `docs/GAPS.md` lists them.

**Keyword-only defaults, imports, `del`, walrus, comprehensions (F8, second round).** A keyword-only parameter whose default is not a constant in a nested def, a lambda or a method of a run-time class is *closure-supplied*: `cv_lift_params` takes it out of the parameter (flag `PF_CLOSURE_KW`), the closure's defaults tuple carries it after the positional ones, `rt_closure_new` splits the two and `bind_sig` reads it from `rt_sig.kwvals` (`kwhasdef[i] == 2`). A module is not a value, so a nested function that uses a name its enclosing function binds by `import` / `from ... import` (also `lazy import`) repeats that one import in its prologue instead of capturing it (`cv_import_scope`, `cv_import_copy`); a lambda in that position becomes a lifted def. `del x` of a cell variable is `__canopy_cell_del(cell, name, is_free)` (empties the cell, `NameError` / `UnboundLocalError` when it is empty), a walrus on a cell is `__canopy_cell_set(cell, v)` (which returns `v`), and an `except ... as e` whose name is a cell clears the cell after the handler. `src/closures_lift.odin` runs before the conversion: a list/set/dict comprehension whose lambdas use its variable becomes a nested def called with the first iterable (the arguments of `range`/`enumerate`/`zip`/`reversed` are passed instead of the iterable), and a module-level lambda that holds a lambda or has a non-constant default becomes a def. A lambda whose body holds `yield` is a generator def hoisted before its statement (`p_parse_lambda`). **Not supported (compile errors).** Class decorators, attributes on functions (`f.calls = 0`), and the forms listed in `docs/GAPS.md` under "Closure forms that still differ from CPython". **Tests.** `tests/dynamic/clo_*.py`, `deco_*.py`, `tests/multi/clo_global_module`, `tests/reject/fv_class_decorator.py`, `fv_global_new_name.py`.


canopy has no generator objects yet (milestone F9). A generator expression is accepted only as the sole argument of a consumer that can run the generator's loops itself, and the compiler **fuses** those loops into the consumer (`src/genexp.odin`, `em_comp_loops` in `src/emitter.odin`): the loops of the generator are emitted inside the consumer, each item is produced and then consumed before the next one is produced, so side effects and exceptions interleave exactly as in CPython and a reduction builds no list. This is the fast path of a fast path / slow path split; the slow path, a real generator object, arrives with F9.

| consumer | how it runs |
|---|---|
| `sum`, `min`, `max` (also `key=` and `default=`) | one step function per item on an accumulator in the runtime (`rt_sum_acc`, `rt_minmax_acc`); `rt_val_sum` and `rt_minmax_key` use the same accumulators; constant memory |
| `any`, `all` | the fused loop leaves with a `goto` at the first deciding item; the items after it are never produced; they also take any other iterable |
| `set`, `frozenset` | each item is hashed and added as it is produced, so an unhashable item raises before the next item is produced |
| `list`, `tuple`, `sorted` | the whole collection is built anyway, so the comprehension loop (item by item) is already CPython's order |

Evaluation order is CPython's: the outermost iterable is evaluated first, when the generator is created, and everything else lazily (the first loop opens before any condition or element code; inner iterables are evaluated on each outer item). `key=` and `default=` of `min`/`max` come after the outermost iterable and before the items, so the checker accepts only a name, a lambda or a literal there (`ck_gen_key_default`); anything else is a compile error rather than a different order. The generator's frame counts for the recursion limit (`rt_enter`/`rt_leave` around the loops).

Not fused, still a compile error until F9: a generator expression that is stored in a variable, returned, passed to a user function, given to `str.join`, `enumerate`, `zip` or `next`, or used as the iterable of a `for` or a comprehension. F9 adds generator objects for those and keeps the fused loop as the fast path of the consumers above. `any` and `all` are builtins from this work, so a program can no longer rebind those two names (the rule for every supported builtin); they are registered only for a program that mentions them, which keeps the symbol numbers, and so the generated C, of every other program unchanged.

The earlier design point P5 (generator expressions evaluated eagerly as a list) is superseded by this section. Tests: `tests/run/gen_*.py`, `tests/run/err_gen_*.py`, `tests/dynamic/*gen_*.py`, `tests/reject/gen_*.py`; benchmarks `bench/genexp_reduce.py`, `bench/genexp_any_all.py`.

## Warnings

canopy has compile-time warnings and the widening plans that keep annotations as hints.
`warnings_prepare` in `src/warnings.odin` runs at the start of `check()` (before the checker's
fixpoint rounds) on the source AST as a persistent fixpoint (up to 12 passes, stopping when no
plan, alias or widened declaration changes) and computes the diagnostics, three widening-plan maps
(`w_plan_var_width`, `w_plan_arg_width`, `w_plan_ret_width`) and the container-element widening
maps (`w_var_widened`, `w_field_widened`, `w_var_tainted`, `w_field_tainted`, `w_func_ret_loose`)
that the checker and the pass itself consult; the driver's `warnings_run` prints the stored
diagnostics after `check()` accepted the program and before `emit_c()`. Output goes to stderr:

```
file:line:col: warning: message
<source line>
<spaces>^
```

col is 1-based and the caret points at the thing assigned, passed or returned (for
`p1.age = "22"` it points at the `age` attribute, column 4), and the caret line preserves tabs.
Diagnostics are sorted by source position and deduplicated by (position, kind); the pass runs once
on the source AST (not once per specialised function copy), so a site inside a generic function
warns once. The message templates are:

```
<slot> is declared <type> at line N, but <type> is assigned here [-Wannotation]          (A1)
<Slot> is <type> (from parameter '<name>: <type>' at line N), but <type> is assigned here [-Wannotation]   (A2)
parameter '<name>' of <func> is <type> (line N), but <type> is passed here [-Wannotation]   (A3)
<func> is declared to return <type> (line N), but <type> is returned here [-Wannotation]    (A4)
<slot> is declared <container> at line N, but <type> is <appended|inserted|added|stored> here [-Wannotation]   (A5)
<slot> is declared <container> at line N, but <type> is used as a key here [-Wannotation]
<place> holds <type> and <type>, so it is stored as a tagged value and access is slower [-Wmixed]   (M)
```

A1 uses the declaration's name (`x is declared Optional[int] at line 6`) or the class field's
qualified name (`Person.age is declared int at line 2`); A2 uses the class field's qualified name
and the inferred parameter. A5 uses the same labels: `xs is declared list[int] at line 1, but str
is appended here`, `parameter 'a' of add is declared list[int] at line 3, but str is appended
here`, or `Box.items is list[int] (from parameter 'items: list[int]' at line 15), but str is
appended here`.

**Default-on rule (a short list, not a full type checker).** A warning fires when a value known in
the annotation-level type system does not fit a place whose type comes from a declaration:

1. Annotated variables (`Ann_Assign` and later plain/augmented assignments to the name), matching
   the annotation's type. `Optional`/`Union` target types accept their members; `int` and `bool`
   fit `float`, `bool` fits `int`; `float` does not fit `int`, `int` does not fit `bool`.
   `list[T]`, `dict[K, V]`, `tuple[...]`, `set[T]` check display/container types recursively.
2. Class-level field annotations (`class C: x: T`). Annotation-only class-body annotations are
   accepted by the checker and have no run-time effect (annotation assignments with a value stay
   rejected as class-body assignments).
3. Fields whose type mypy infers from `self.f = <annotated parameter>` in `__init__`. The field
   takes the parameter's annotation; subsequent stores to the field (in methods or outside the
   class) are checked against it. The message names the declaration:
   `Person.age is int (from parameter 'age: int' at line 2), but str is assigned here [-Wannotation]`.
4. Annotated parameters receiving an argument at a direct call to a user function, user method or
   class constructor (positional and keyword arguments, bound to the parameter list).
5. `return <expr>` against a `-> T` annotation (and bare `return` as `None`).
6. Container element stores against a container annotation (`list[T]`, `dict[K, V]`, `set[T]`,
   `tuple[...]`, nested): `append`, `insert`, `extend`, `+=`, subscript stores, `setdefault`,
   `update`, set `add`/`update`/`|=`, and displays or comprehensions at the annotation. The
   warning names the declared container at the store site and the caret points at the stored
   value (or key). A store through an untyped parameter, untyped field or bare container has no
   annotation to contradict: the container is widened conservatively without a warning.

The warning type system in the pass keeps what the checker's implementation types collapse:
`Union`/`Optional` members, container type arguments, class instance types and field types. It
infers expression types for literals, names, fields, subscripts of annotated containers, calls with
annotated returns, constructors, common builtins/methods, binary/unary/comparison operators,
displays, comprehensions and conditionals. Unknown types are `Any` and compatible with everything.

**Where it runs and how widening works.** `warnings_prepare` runs the pass repeatedly to a
fixpoint (bounded at 12 passes) before the checker rounds. Each pass builds class/function
signatures and field types first (`w_build_classes_and_funcs`, `w_build_fields`), checks
module-level statements and class method bodies in source order (`w_walk_stmt`,
`w_check_function`), and finally checks module function bodies. Assignments are checked in
`w_store_target`/`w_warn_var_conflict`/`w_warn_field_conflict`, calls in
`w_check_call_args`/`w_check_one_param`, returns in `w_check_return`, and container element
stores in `w_container_store_value`/`w_check_container_method`. Compatibility is `w_compatible`.
Annotation shapes (`WType`, parsed from the source annotation and cached per node in
`w_anno_cache`) keep `Union`/`Optional` members, container arguments, instance types and field
types; a container shape and its aliases are tied together in a union-find (`w_uf`). A shape
becomes *loose* (`w_mark_loose`, `w_loose_roots`) when a contradicting element can reach it or
when it cannot be proven safe; `w_eff_elem`/`w_eff_key`/`w_eff_val` then yield the loose marker
(`wn_loose`) on reads. Loose/risky values mark variables and fields as widened (`w_var_widened`,
`w_field_widened`, persisted across passes) and set the position plans. `w_node_arbitrary`
separates values that can be any Python object (untyped functions, untyped parameters, widened
variables) from values whose type our model merely lacks for an argument or return, so call
results are marked loose (`w_func_ret_loose`) only where a contradiction is possible without
changing the generated C of mypy-clean programs. A place gets a widening plan when its value
contradicts the declaration **or** its source-level type is unprovable/`Union` (`w_risky`): the
plan marks the target position, argument position or function definition position. The checker
applies the plans so mismatched annotations never reject the program and never leave a checked
unbox on the mismatched slot:

* **Annotated variable** (`ck_store_check`, `Ann_Assign`, `Aug_Assign`): a planned or direct
  mismatch widens the symbol to `TY_VALUE` (persisted in `ck_value_vars` across rounds; later
  reads and operations are dynamic). `ck_force_value_sym` also handles an annotated parameter
  assigned inside a body (`ck_value_params`).
* **Annotated parameter**: a direct call to a module function with a planned or direct mismatch
  puts `TY_VALUE` in that parameter's position of the instance key (`ck_get_inst` copies the
  function body, `ck_activate` gives that copy a `Value` parameter), so matching calls keep the
  fast typed copy and mismatched calls run on a `Value` copy. Methods and constructors have one C
  function, so `ck_method_args` widens that annotated parameter to `Value` for all calls
  (`ck_value_params`, used by `ck_collect_method`). Calls through function values make every
  annotated parameter `Value` in the dynamic instance (`ck_tmpl_dyn_inst`), and risky dynamic
  method calls widen the named methods' annotated parameters (`ck_dynamic_args_maybe_force`).
  A parameter default that contradicts its annotation widens the parameter in `ck_check_params`.
* **Return**: `w_plan_ret_width` keyed by the function definition position makes `ck_activate` /
  `ck_collect_method` set a declared return to `TY_VALUE`; an instance with a widened parameter
  also widens its non-`None` declared return, and a return check that finds a mismatch calls
  `ck_force_ret_value` (`ck_value_rets` persists it). A function with an inferred return already
  joins its returns through `ck_ret_note`.
* **Container element** (warning pass only; the checker already stores every container element as
  a `Value`): a container store marks the container's closed shape group loose and warns
  (`w_container_conflict`) when the stored value contradicts the declared element, key or tuple
  item type. Passing a container to a function or method aliases the argument shape with the
  parameter shape (`w_alias_union`), returning it aliases it with the return shape, and assigning
  it through another variable or field aliases the shapes too, so a contradiction anywhere in the
  alias group reaches every reader. Loose reads into annotated variables/parameters/returns set
  the same position plans (`ck_store_check`, `ck_get_inst`/`ck_activate`, `ck_collect_method`), so
  the receiving slot is a tagged `Value` and no checked unbox can fire on a contradicted element.

**Container element widening and checked unboxes.** Container annotations are modelled by the
warning pass while the checker stores every element as a `Value`. Every way a contradicting
element can enter is tracked: `append`, `insert`, `extend`, `+=`, subscript store, dict
key/value stores, `setdefault`, `update`, set `add`/`update`/`|=`, and literals or comprehensions
assigned at the annotation; nested containers (`list[list[int]]`, `dict[str, list[int]]`) and
aliases through variables, fields, function parameters/returns and other containers are tied
together. Reads (`xs[i]`, `for` targets, unpacking, comprehensions, `pop`, `get`, `values`,
`items`, `sorted`, `sum`, `min`/`max`, copies, method results, arguments and returns) yield the
loose marker once the shape is loose, so any annotated slot receiving one is widened. A
contradiction at a visible store site prints the A5 warning once; where canopy cannot see the
store against an annotation (an untyped function body or untyped parameter), it still widens
conservatively and matches `python3` without warning. The checked unboxes (`rt_val_as_*`,
`em_check_num`) stay only for slots the analysis proved free of contradictions; all nine
`bench/` programs and all 453 `tests/run` programs (mypy --strict clean) produce byte-identical
C before and after this rule.

**Opt-in mixed-type hints (`-Wmixed`).** Untyped variables, fields and unannotated returns do not
warn by default. With `-Wmixed`, when one untyped place receives two different concrete static
types (for example `int` then `str`; numeric mixes too, since canopy stores them as a `Num` tagged
value), the pass warns once per place at the site that first mixes them:

```
field Box.v holds int and str, so it is stored as a tagged value and access is slower [-Wmixed]
```

**Flags.** `-w` turns all warnings off (it wins over the other two). `-Werror` prints each
diagnostic with `error:` in place of `warning:` (the text, including the tag, stays the same) and
exits 1 before writing the C file or building the binary. `-Wmixed` enables the mixed-type hints.
The usage text lists all three.

**Deliberate gaps (mypy --strict flags these; canopy does not default-warn).** Flow narrowing is
not modelled: a value whose source-level type is a `Union`/`Optional` is treated as compatible when
used as a source (so `n: int = opt` warns only if `n` is assigned a concrete non-int, while a
narrowed `Optional[int]` never false-warns). Also not warned: retyping of an unannotated variable
(the opt-in `-Wmixed` instead), fields inferred from literals/other expressions (unannotated fields
are tracked only by `-Wmixed`), generic type-argument invariance, container stores through a path
the analysis cannot connect to the annotation (an untyped parameter or untyped function body
widens without a warning), augmented-assignment operand errors inside dynamic `Value` expressions
(`field += "a"` when the field is not numeric), bare `return` against `Optional[T]`, and mypy's
untyped-definition errors (canopy has no such warning). Two forms are rejected by the existing
checker itself, not because of this rule: `tuple[T, ...]` annotations (`dict.update(**kwargs)` was another; it now works).
Assignments to an untyped variable do not get default warnings because the type is inferred, not
declared.

Current list: `docs/GAPS.md`.

**Tests.** `tests/run_tests.py` reads leading headers `# warning: <line>: <text>` (expected warning,
line exact, text a substring; repeatable), `# warning-col: <line>: <col>` (the warning must be
reported at that column, so the caret position is tested), `# flag: <arg>` (extra canopy flags for
that program) and `# expect-error: <substring>` in the new `tests/warnings` group. Every program in `tests/run`
must produce zero default warnings (the harness fails on any warning line there, and rejects a
`# warning:` header in that group); `tests/dynamic` and `tests/codon_gap` may warn, and their
warnings are ignored unless a program declares `# warning:` headers, which are then checked
exactly. The 12 reject tests that existed only because a value contradicted an annotation were
moved to `tests/warnings` with warning headers, together with new
tests for cases 4-7, the matching-plus-mismatching call copies, and the container element entry
and read routes (`tests/warnings/cont_*.py`).

## Portable C (plain C11)

**Rule.** `runtime/*.c`, `*.h`, `*.inc` and every line of C the emitter writes are ISO C11: no compiler extension and no `#if` speed path, so there is one implementation.
By design, all compiler extensions are disallowed even where overflow checks and int math cost more; speed is recovered in plain C11 (see below). A change must never
trade portability for speed. No program's output changed: the whole harness and the differential test below compare with `python3`.

**What was removed.** The counts are occurrences of the spelling in the baseline compiler binary (`strings`, which includes comments; baseline = the head when this task started); the new build has none of them.

| Spelling (baseline count) | Used for | Plain C11 replacement |
|---|---|---|
| `__builtin_add_overflow` (2), `__builtin_sub_overflow` (1) | `rt_add`, `rt_sub` | unsigned wrap (`rt_wrap`) and a sign-bit XOR test: `((a ^ r) & (b ^ r)) < 0` |
| `__builtin_mul_overflow` (4) | `rt_mul` | a `double` pre-check (`|a*b|` below 9.2e18 cannot overflow), else `rt_mul_slow`, an exact 64x64 to 128-bit product on 32-bit halves |
| `__int128` (27), `rt_i128` | wide sums, `comb`, range slices, `int / int` | `rt_wide { uint64_t lo, hi; }` with `rt_wide_mul_u64`, `rt_wide_mul_i64`, `rt_wide_add_i64`, `rt_wide_to_i64`, `rt_wide_to_double` (sticky-bit rounding) and `wide_div_u64` (`rt_math.inc`) |
| `__builtin_clzll` (2) | bit lengths (`int / int`) | `bit_length_u64`, a binary search |
| `__builtin_frame_address` (3) | recursion guard (`rt_enter`, `rt_nest_enter`, `stack_setup`) | the address of a local `char probe`, cast to `uintptr_t` |
| `__builtin_longjmp` (2) | only in comments | comments corrected; the code uses `longjmp` |
| `__attribute__` (5; four are `noinline`) | the four `obj_*_val` helpers; unused class helpers | `noinline` dropped (measured below); the emitter tracks which `cls_<C>_cast` helpers the code calls and defines only those (`em_cast_used`), and `cls_<C>_desc` is no longer `static` (clang rejects an unused static under `-Wall -Werror`) |
| `__GNUC__` (2), `__clang__` (1), `__has_warning` (1) | a guarded block of warning pragmas in the emitted C | one unguarded `#pragma GCC diagnostic ignored "-Winfinite-recursion"`; C11 6.10.6 says a pragma the compiler does not know is ignored |

Other rewrites that follow from these: repeat bounds are checked as `n > MAX / len` before multiplying (`rt_cont.inc`, `rt.c`); `lcm`, `isqrt`, `factorial` and `perm` bound-check in `uint64_t`; the emitted local arrays
have an explicit size (`rt_val t5[2] = { ... }`, `rt_iter t6[2]`), because TinyCC 0.9.27 rejects an unsized local array with non-constant initialisers.

**How it is kept so.**

- `tests/run_tests.py` scans every `runtime/*` file and the generated C of every program for the banned spellings (`BANNED_C`: builtins, 128-bit types, attributes, `typeof`, `asm`, `__has_*`, `__GNUC__`/`__clang__`, statement expressions,
  case ranges, `?:`, binary literals), after removing string and character literals. The group `portable` holds that scan per file, its self-test (every banned spelling must be caught, ordinary C must not be), and `tests/edge_check.py`.
- `CFLAGS` of the harness now has `-pedantic-errors`; the runtime and every emitted program build with `-std=c11 -pedantic-errors -Wall -Wextra -Werror`.
- `tests/edge_check.py` drives `tests/edge_driver.c` (which includes `rt.c`) against Python's big ints for add, sub, mul, floordiv, mod, truediv, shl, shr, pow, neg, abs, range slices and `in range`, `sum`, `comb`, `perm`, `lcm`, `isqrt`,
  `factorial` and list, tuple and str repeat, at and around 2**31, 2**32, 2**53, 2**62 and 2**63.
- Programs: `tests/run/portable_int_edges.py`, `tests/run/portable_math_edges.py`, `tests/dynamic/portable_value_edges.py`, `tests/runtime_errors/portable_overflow_edges.py`.
- `tests/portable_cc.py --compiler gcc|tcc` builds the C of every program of `run`, `dynamic`, `codon_gap`, `warnings` and `multi` in Docker (`--rm --memory=2g --pids-limit=256`) and compares stdout and exit code with `python3`. `gcc` is the `gcc:14` image at
  `-std=c11 -pedantic-errors -Wall -Wextra -Werror -O2 -lm`; `tcc` is TinyCC 0.9.27 (no GNU extensions at all), so any extension left anywhere is a compile error there.
- `tests/portable_native.py` does the same with the C compiler of the machine it runs on, without Docker (default `clang`, at `-std=c11 -pedantic-errors -Wall -Wextra -Werror -O2 -lm`), and prints the count of matching programs per group. It is the check of the decision "macOS first, Linux later" (docs/GAPS.md, section 5): run on a Mac with Apple clang. `tests/portable_cc.py` is not part of that verification: its GCC 14 and TinyCC rows below were run in Docker at an earlier commit and were not rerun at the final head (not checked).

**Results at revision 296** (later commits changed comments, benchmark files and docs only; the generated C is the same):

| Check | Expected | Observed |
|---|---|---|
| `python3 tests/run_tests.py --require-mypy` (Apple clang 21, `-pedantic-errors`) | 0 failed | 2979 passed, 0 failed (lexer: 10 skipped) |
| `tests/portable_native.py` (Apple clang 21, arm64, at the final head: `src/` and `runtime/` unchanged since revision 2a4) | 954 compile, 954 match | 956 programs, 954 emitted, 2 skipped (`# expect-error`), 954 compiled and match python3, 0 compile failures, 0 mismatches (run 524, dynamic 356, codon_gap 20, warnings 46, multi 8) |
| `tests/portable_cc.py --compiler gcc` (GCC 14.4.0, aarch64 container; Docker, earlier commit, not rerun at the final head: not checked) | 954 compile, 954 match | 956 programs, 954 emitted, 2 skipped (`# expect-error`), 954 compiled, 954 match python3, 0 mismatches |
| `tests/portable_cc.py --compiler tcc` (TinyCC 0.9.27, aarch64 container; Docker, earlier commit, not rerun at the final head: not checked) | 954 compile, 954 match | 954 compiled, 954 match python3, 0 mismatches |
| differential edge test (`tests/edge_check.py`) | all agree | 530665 of 530665 |
| banned-spelling check on a runtime seeded with `__builtin_add_overflow` and `unsigned __int128` | fails, names both | `FAIL portable/rt_math.inc`, `line 574: __builtin_add_overflow`, `line 575: __int128`; the real runtime: 18 passed |

What TinyCC could not do, in the order found: (1) unsized local arrays with non-constant initialisers (`error: index too large`; seen in 2 of the first 3 programs tried, the count over all programs was not taken before the fix): fixed by sizing the array in the emitter; (2) one run-time crash, not a missing feature: a variadic call
whose last argument is a call taking a 16-byte struct by value (`rt_fail_fmt("...", c->name, name->s.p, tag_name(v))` in `rt_val_setattr`) segfaults with TinyCC 0.9.27 on AArch64 (reproduced in a 20-line program with no canopy code);
fixed by computing `tag_name(v)` into a local first. Other `rt_fail_fmt` calls with two nested calls (`tag_name(a), tag_name(b)`) pass the tests; whether they are safe is not checked beyond that. Everything else compiled and ran.

**Cost, measured.** `python3 -I bench/compare.py --base <baseline canopy> --new <new canopy>` builds each `bench/*.py` with both compilers, requires identical output and exit code 0, then times them interleaved (alternating which goes first), best of 7;
a program whose best times differ by more than 5 % is run again 31 times (min and median). Apple clang 21, arm64, `cc -std=c11 -O2`. The existing benches run 2 to 230 ms, so a few percent there is noise.

| Program | Before (s) | After (s) | Change | Rerun, 31 runs (min / median) |
|---|---|---|---|---|
| `micro_int_checks` (new: add, sub, mul, shifts on values the C compiler cannot bound) | 0.7002 | 0.8061 | +15.1 % | 0.7010 / 0.7044 to 0.8066 / 0.8086: +15.1 % / +14.8 % |
| `micro_recursion_guard` (new: calls whose body is the call) | 0.2871 | 0.2785 | -3.0 % | not over 5 % |
| `micro_try_heavy` (new: try / except / finally on every iteration) | 0.1849 | 0.1861 | +0.7 % | |
| `class_particles` | 0.2338 | 0.2303 | -1.5 % | |
| `float_mandel` | 0.0213 | 0.0213 | +0.2 % | |
| `genexp_any_all` | 0.0024 | 0.0024 | +0.1 % | |
| `genexp_reduce` | 0.0394 | 0.0402 | +2.1 % | |
| `int_collatz` | 0.1239 | 0.1231 | -0.7 % | |
| `list_dict_sieve` | 0.0655 | 0.0658 | +0.4 % | |
| `recursion_fib` | 0.1055 | 0.1053 | -0.2 % | |
| `string_append` | 0.0038 | 0.0038 | -0.8 % | |
| `string_index` | 0.0674 | 0.0686 | +1.7 % | |
| `value_tree` | 0.1207 | 0.1236 | +2.4 % | |
| `value_untyped` | 0.0507 | 0.0514 | +1.4 % | |

Reading: only the micro that keeps every overflow check slowed down by more than 5 %. The recursion guard did not get slower (the address of a local does what `__builtin_frame_address` did). Dropping `noinline` from the `obj_*_val`
helpers cost nothing measurable on the Value-heavy benches (`value_tree`, `value_untyped`, `class_particles`). The micro outputs equal python3's at reduced loop counts and equal the baseline's. The three micros and the harness are in `bench/`;
the micros take their numbers from a generator the C compiler cannot bound, so every operation keeps its check (a loop counter bounded by `range` lets a compiler drop them, as the builtins do).

**`setjmp` against `_setjmp` (macOS).** `python3 -I bench/setjmp_compare.py --canopy <canopy>` builds `bench/micro_try_heavy.py` once with `_setjmp` and once with `setjmp` (the `RT_SETJMP` block of `rt.h` rewritten in a copy of the runtime) and times
them interleaved, 15 runs: `_setjmp` min 0.1865 s, median 0.1891 s; `setjmp` min 8.0856 s, median 8.2555 s (about 43 times slower: the macOS `setjmp` saves the signal mask with a system call on every `try`). The runtime keeps `_setjmp` on
`__APPLE__` and `setjmp` elsewhere (glibc and musl save no mask). It names a libc function, not a compiler extension, but `_setjmp` is POSIX/BSD and not ISO C11, and it is the one `#if` left in the runtime. This trade-off is listed as open in `docs/GAPS.md`.

**Speed recovery and unboxed `list[int]` fast path (plain C11, built and measured).** Rules: plain ISO C11 only (`-std=c11 -pedantic-errors -Wall -Wextra -Werror`, no extensions or `#if` speed paths), exact CPython 3.15 behaviour (including F13 big ints, `bool`, aliasing, wrong annotations, and `list` subclasses), and each step judged by `bench/compare.py` and the full harness.

1. *Emitter interval/range analysis (`src/intrange.odin`, `src/emitter.odin`).* Tracks closed `int64_t` intervals across constants, `len(...)`, `for i in range(...)` counters, `x % c`, `x & c`, `x >> c`, `x << c`, `if`/`while` comparison guards, and fixed-point loop/function-return bounds. When operands and result provably fit `int64_t` with no signed overflow UB and no chance of big-int promotion, the emitter emits plain `int64_t` `+`, `-`, `*`, `%`, `//`, `<<`, `>>`, `&`, `|`, `^`, comparisons, and direct index/range-bound reads without `rt_idx`/`rt_big_*` checks.
2. *Cheaper plain-C11 runtime checks (`runtime/rt.h`, `runtime/rt_big.inc`).* `rt_mul` and `rt_imul` first test whether both operands fit in signed 32 bits (`((((uint64_t)a + UINT64_C(0x80000000)) | ((uint64_t)b + UINT64_C(0x80000000))) >> 32) == 0`) before the `double` pre-check and big-int/128-bit slow path; `rt_ishl` is `static inline` in `runtime/rt.h`. Tried and dropped: emitter power-of-2 `%`/`//` strength reduction to `&`/`>>` (`micro_int_checks` 0.4623s -> 0.4645s, no gain over clang's optimization of inlined `rt_imod`/`rt_ifloordiv`).
3. *PyPy-style unboxed `list[int]` strategy (`runtime/rt.h`, `runtime/rt_cont.inc`, `runtime/rt_meth.inc`, `runtime/rt_val.inc`, `runtime/rt_iterfn.inc`, `runtime/rt_payload.inc`, `src/emitter.odin`).* `struct rt_list` stores `uint8_t kind` (`RT_LIST_EMPTY`, `RT_LIST_INT`, `RT_LIST_VAL`) and `union { rt_val *v; rt_int *i; } u`. Empty lists start `RT_LIST_EMPTY`, enter unboxed `RT_LIST_INT` (`int64_t` array, 8 bytes/element) on the first plain `RT_T_INT` element, and promote in place via `rt_list_box` to `RT_LIST_VAL` whenever any non-int, `bool` (`RT_T_BOOL`, keeping `repr([True, 1]) == "[True, 1]"` and `type(xs[0]) is bool`), or big int (`RT_T_BIG`) is stored—so all aliases and `list` subclasses immediately see the boxed storage even when annotations are wrong. `rt_list_get`, `rt_list_set`, `rt_list_append`, `rt_list_append_i64`, `rt_list_item`, and `RT_T_INT` fast paths `rt_vadd`/`rt_vsub`/`rt_vmul`/`rt_vmod`/`rt_vfloordiv`/`rt_vappend`/`rt_vand`/`rt_vor`/`rt_vxor`/`rt_veq`..`rt_vge`/`rt_vtruthy` are `static inline` in `runtime/rt.h` (using scalar field stores in `rt_list_set`/`rt_list_append` to avoid an ARM64 16-byte SIMD store-forwarding stall on `list_dict_sieve`); `sum`, `min`, `max`, `sort`, `reverse`, `copy`, `concat`, `repeat`, `slice`, `extend`, `contains`, `==`, `<`, `repr`, and `list(range(...))` have native `RT_LIST_INT` paths. By design, scope covers `list[int]` only, not `dict`, `set`, `tuple`, or class fields.
4. *Measured (`bench/compare.py --runs 7 --rerun 31 --threshold 5`, Apple clang 21 arm64, `-std=c11 -O2`; all 16 benchmarks identical output, 0 regressions > 5 %).* New benchmark `bench/list_int_ops.py` (appends, indexed reads/writes/swaps, `for x in xs` sum; output `29755857327` matching `python3`): `python3` 0.4490 s min / 0.4542 s med vs final canopy 0.0238 s min / 0.0253 s med (18.8x faster min / 18.0x faster med).

| Program | Baseline -> Part 1 (31-run min / med) | Part 1 -> Part 2 (31-run min / med) | Baseline -> Final (31-run min / med) |
|---|---|---|---|
| `list_int_ops` (new) | 0.0799 -> 0.0806 (+0.9 %, 7-run) | 0.0861/0.0895 -> 0.0262/0.0283 (**-69.6 % / -68.4 %**) | 0.0834/0.0898 -> 0.0256/0.0286 (**-69.3 % / -68.2 %**) |
| `micro_int_checks` | 0.7317/0.7342 -> 0.4623/0.4638 (**-36.8 % / -36.8 %**) | 0.4675 -> 0.4695 (+0.4 %, 7-run) | 0.7845/0.7983 -> 0.4655/0.4743 (**-40.7 % / -40.6 %**) |
| `int_collatz` | 0.0511/0.0538 -> 0.0453/0.0462 (**-11.4 % / -14.0 %**) | 0.0485 -> 0.0487 (+0.4 %, 7-run) | 0.0532/0.0570 -> 0.0483/0.0499 (**-9.1 % / -12.5 %**) |
| `lib_calls` | 0.0565 -> 0.0586 (+3.7 %, 7-run) | 0.0623/0.0649 -> 0.0528/0.0566 (**-15.2 % / -12.8 %**) | 0.0599/0.0629 -> 0.0535/0.0560 (**-10.7 % / -11.1 %**) |
| `list_dict_sieve` | 0.0754 -> 0.0748 (-0.8 %, 7-run) | 0.0828/0.0915 -> 0.0766/0.0839 (**-7.5 % / -8.3 %**) | 0.0827/0.0909 -> 0.0772/0.0829 (**-6.7 % / -8.8 %**) |
| `value_untyped` | 0.0634 -> 0.0654 (+3.2 %, 7-run) | 0.0697/0.0746 -> 0.0666/0.0698 (**-4.5 % / -6.4 %**) | 0.0669/0.0706 -> 0.0648/0.0693 (**-3.1 % / -1.8 %**) |

Final head verification (macOS Apple clang 21 arm64): `tests/run_tests.py --require-mypy -j 2` 3248 passed, 0 failed; `tests/portable_native.py` 1294 of 1294 emitted programs compiled with `-std=c11 -pedantic-errors -Wall -Wextra -Werror -O2 -lm` and match `python3` (5 expected compile errors skipped); `tests/edge_check.py` 530665/530665; `tests/big_check.py` 28649/28649; `CANOPY_TEST_SPLIT=1` passed on `-k list` (136/136), `-k int` (282/282), `-k big` (200/200). GCC 14 and TinyCC in Docker (`tests/portable_cc.py`): not checked (macOS-first decision).

**Platform choices that stay open** (also in `docs/GAPS.md`): `_setjmp` on macOS; the one unguarded `#pragma GCC diagnostic` (a compiler whose `-Wall` warns on a pragma it does not know, or GCC before 12, was not tried); non-`static` class descriptors;
sized local arrays and the hoisted `tag_name(v)`, which exist because of TinyCC 0.9.27.

## Garbage collector

Canopy's runtime allocator (`runtime/rt_gc.c` + `runtime/rt_gc_{alloc,mark,sweep}.inc`, wired via `runtime/rt.h`, `runtime/rt.c`, `runtime/rt_obj.c`, `src/emitter.odin`, `src/checker.odin`) is a plain ISO C11 hybrid generational mark-sweep garbage collector (conservative C-stack roots, exact type-guided heap tracing with conservative fallback, Go Green Tea-style page-oriented FIFO marking, sticky-mark minor collections with card-table write barriers, and dirty static root tracking) with zero external libraries (`-std=c11 -pedantic-errors -Wall -Wextra -Werror`, no compiler extensions or `#if` speed paths).

**Heap layout and allocation fast path.** Allocations split into three segregated pools (`GC_NPOOLS = 3`): exact-typed scannable objects (`rt_alloc_kind` / `rt_alloc_kind_uninit`, Pool 0), pointer-free leaf buffers (`rt_alloc_atomic`, Pool 1: string buffers, interned name bytes, big-int limbs, `RT_LIST_INT` int arrays, dict index tables, sort scratch arrays, and bytes/bytearray buffers), and generic conservatively scanned objects (`rt_alloc` / `rt_alloc_uninit`, Pool 2). Small scannable slots are zeroed inline via `gc_zero_slot` for 16–64 B classes and `memset` above, while `rt_alloc_kind_uninit` / `rt_alloc_uninit` skip zeroing for callers (`rt_val_str`, `rt_bound_new`, `tuple_alloc_uninit`, `make_view`) that immediately initialize every word before any subsequent allocation:

* **Small objects (`<= 2048` bytes):** 26 segregated size classes (class 0 = 8 B atomic-only; classes 1..25 = 16 B through 2048 B, 16-byte aligned; with 24-byte `rt_dict_entry`, 5/10/21/42/85-entry dict tables pack within 8 bytes of the 128/256/512/1024/2048 B classes) stored in 16 KiB C11 `aligned_alloc`-aligned BiBOP pages (`sizeof(gc_page) == 16384`). Each `gc_page_hdr` packs its hot mark/card fields into the first cache line, followed by interleaved `{ alloc, mark }` bit pairs (`gc_bit_pair bits[16]`) and a union holding either `hi_bits[16]` (atomic 8 B class) or `sc { scanned[16], kinds[496] }` (per-slot scanned bits and 4-bit `RT_GCK_*` kind nibbles, with a `uniform_kind` fast path). Each `(pool, class)` bin holds one active page with an intrusive free list and a bump pointer. At GC start, `gc_flush_bins` reconciles active `alloc` bits; during sweep, empty pages are recycled into a bounded 32-page (`GC_FREE_PAGES_MAX = 32`, 512 KiB) cache before `free()`ing excess pages back to OS `malloc`, and partially-full pages are ordered with denser (`>= 50%` live) pages ahead of sparse pages.
* **Large objects (`> 2048` bytes):** `malloc`/`calloc` blocks with a 32-byte 16-byte-aligned header (`gc_large`) carrying `size`, `dirty_cards` (64-card dirty bitmap), `atomic`, `mark`, `kind`, and `cshift`. Totals `<= 256 KiB` are rounded to exact powers of two starting at 4 KiB so OS `malloc` reuses freed medium blocks cleanly. Dead large objects are `free()`d directly on sweep.
* **Go Green Tea-style FIFO page marking & exact heap tracing:** When `gc_mark_small` marks a slot on a scannable page, it enqueues the *page* once onto a FIFO ring buffer (`gc_pq`) instead of pushing individual object pointers. `gc_drain_marks` streams through queued pages in memory order (`mark & ~scanned`), maximizing cache locality. `gc_scan_obj_exact` dispatches on the 4-bit `RT_GCK_*` kind (`PTR0` for `rt_str_box`/`rt_view`/`rt_name`, `VALS`, `TUPLE` for `rt_tuple` and layout-matching `rt_shape_bag`, `LIST`, `DICT`, `DICT_ENT`, `SET`, `SET_ENT`, `NTAB`, `NTAB_ENT`, `OBJ_PLAIN` tracing `o->cls`, `o->extra`, and inline `RT_CLS_GC_EXACT` `rt_val` fields, `FUNC`, `BYTES`, `PTRS` for `name_tab`/`fattrs`/MRO arrays, `IMMUTABLE`, and `CONSERVATIVE` fallback) to trace only real pointers and pointer-tagged `rt_val` slots, avoiding both unnecessary word probes and heap-to-heap false retention.
* **Generational sticky-mark minor GC & card-table write barriers:** Surviving objects keep their `mark` and `scanned` bits across minor collections so long-lived module/class/cache graphs are not retraced. Mutations that may store a young pointer into an old exact container invoke `rt_gc_wb` / `rt_gc_wb_val` / `rt_gc_wb_range`, setting the corresponding 256-byte card bit in `gc_page.h.dirty_cards` (small Pool 0 pages) or 64-card bit in `gc_large.h.dirty_cards` (large exact arrays, scanned by `gc_scan_large_dirty_cards`). Unbarriered Pool 2 conservative old pages (`gc_cons_old_pages`) and conservative large objects (`gc_cons_large`) are scanned conservatively as minor roots for soundness.
* **Interior pointers & L1 minor bitmap filtering:** `gc_prepare_flat_map` maintains an L1-resident flat page-presence bitmap (`gc_flat_bits`, up to 2 GiB VA span = 16 KiB, updated incrementally between minor GCs with `gc_pdir` fallback). During minor GC, `gc_minor_fbits` marks only pages that received allocations since the last collection (`alloc_dirty == 1`) alongside a young-only sorted large-object array (`gc_young_large`) and tight `[gc_mark_min, gc_mark_max)` bounds, rejecting pointers to clean old pages and old large objects in L1 without dereferencing page headers or binary-searching the full large list. Interior pointers (string slices, `rt_str_index`, `bytes`/`memoryview` slices) still mark their containing block alive via 14-bit page masking and branchless `inv_slot8` slot indexing.
* **Lazy containers & stack call buffers:** Empty `rt_dict` instances (`rt_dict_new()`, `rt_dict_new_cap(0)`, `dict.clear()`) defer allocating `ent`/`idx` until first insertion while preserving CPython 3.15 unhashable-key error semantics; `rt_tuple_new(0)` returns the singleton `rt_tuple_empty()`; dynamic `ntab` attribute tables start at 4 slots; and call-argument assembly in `call_self`, `invoke_func`, `call_func`, `call_special_kw`, `call_func_kw`, `rt_call_kw`, `bind_sig`, and `rt_call_ex` uses fixed stack buffers (`<= 16` positional/keyword args, `<= 32` parameter flags) with heap fallback only for larger arities.
* **Adaptive minor/major trigger:** Minor collections trigger at `clamp(live_bytes / 2, 4 MiB, 12 MiB)` (`GC_MINOR_MIN_THRESHOLD`..`GC_MINOR_MAX_THRESHOLD`); major full collections trigger when `live_bytes >= max(8 MiB, 1.5 * major_live_bytes)`, after `32` consecutive minor cycles (`GC_MAX_MINORS`), or on explicit `gc.collect()`. Static roots in `gc_roots[]` are sorted and coalesced into contiguous spans before scanning. Mark/page queue overflow falls back cleanly to fixpoint linear page scanning.

**Root registration (including split-module builds).**

* **Stack & registers:** `main` runs through `rt_run_main` (anchoring the stack base above `canopy_main`). On collection, `setjmp(regs)` spills callee-saved registers onto the stack and a call through a `volatile` function pointer (`gc_scan_stack_fn`) forces caller-saved spills and prevents `-O2` inlining while scanning the stack with `memcpy` (strict-aliasing-clean C11). Both `gc_scan_range` and `gc_mark_ptr` recognize raw pointers and NaN-boxed pointer words (`(w >> 49) == 1u`, unmasked with `RT_PTR_MASK`), ensuring live 8-byte `rt_val` locals/registers are always retained.
* **Dirty static GC root tracking across split modules, static classes, and ICs (`src/emitter.odin`, `runtime/rt_gc_{alloc,mark}.inc`):**
  * *Per-module globals (`rt_gc_mod_roots`):* `em_gc_emit_roots` groups non-scalar Python globals (`py_*`), function records (`*__fn`), default arrays (`*__dflt`), and class tables by `split_tag_owner`, emitting a `canopy_m<T>_roots` descriptor registered via `rt_gc_register_mod_roots` in each module's `canopy_m<T>_gc_roots(void)` (preserving split-module object cache reuse). Emitted writes to module globals mark only their owning module dirty via `rt_gc_mod_dirty` / `rt_gc_mod_dirty_val` (and `if (v.big) rt_gc_mod_dirty(...)` for `rt_pint`), so minor collections scan only modules dirtied since the previous cycle while major collections scan all modules.
  * *Static `rt_class` descriptors:* `rt_gc_register_class` tags each static class with `RT_CLS_GC_STATIC` and tracks mutations with `RT_CLS_GC_DIRTY` (`rt_gc_enable_static_class_dirty_tracking`, `rt_gc_class_dirty_slow`, `rt_gc_wb_ntab_slot`), so minor collections scan only dirtied static classes instead of every runtime and emitted class descriptor.
  * *Per-callsite IC tables:* `rt_gc_register_ic_tables` registers `canopy_aic`/`canopy_cic`/`canopy_sic` with `&rt_mro_epoch`. Populating an IC slot calls `rt_gc_{aic,cic,sic}_dirty`, setting live (bit 0) and dirty (bit 1) flags in `e[0]._pad`, so minor GC scans only dirty IC entries and major GC scans only live IC entries (never faulting untouched BSS IC pages).
* **Runtime static roots:** `gc_mark_runtime_roots` scans the small always-live runtime roots in `gc_roots[]` (`rt_argv`, `rt_cur_exc`, `rt_handled`, `name_tab`, `ntab_dscratch`, `cls_created`, `sg_hint_*`, `fattrs`, `g_tab`, `g_extra`, `native_mods`, `io_std_streams`, `tm_module_obj`, `atexit_cbs`, `rt_empty_tuple`, `by_lit_cache`, `by_cm_revs`/`by_cm_cur`, `pfs_fork_*`, `ose_names`, `sort_keys*`, `pl_samples`, `sg_*`, `rt_aug_*`), registered subsystem root hooks (`gc_root_hooks`, including active `repr_stack`), pending finalizers, and the dirty/full module, static-class, and IC root sets above.

**Weak caches and `__del__` finalizers.**

* **Weak `sbuf` and `str_ncp`:** `sbuf_tab` is allocated via `calloc` outside the GC heap and is not rooted; `rt_sbuf_sweep` drops unmarked entries before dead blocks are freed/reused. `rt_str_ncp_clear` clears `str_ncp`'s one-entry cache on every sweep to prevent ABA stale hits.
* **`__del__` finalizers (`src/checker.odin`, `runtime/rt_inst.inc`, `runtime/rt_gc_sweep.inc`):** `"__del__"` is accepted in `CK_SPECIAL_METHODS`. `rt_class.ready` bit 1 (`RT_CLS_HAS_DEL`) flags classes that define or inherit `__del__` (checked with one bit-test in `rt_obj_new`, zero cost for classes without `__del__`). On collection, Phase 2 moves unreachable finalizable objects out of `gc_fin_list` into `gc_fin_queue` (so `__del__` can never run twice even if `self` is resurrected), rescues their transitive graphs for that cycle, and Phase 5 drains `gc_fin_queue` outside the collecting lock with a re-entrancy guard (`gc_in_finalizer`), saved/restored runtime exception/scratch state, and an `rt_try` wrapper per call. `rt_finish()` runs `rt_gc_shutdown()` before `out_flush()`, collecting unreachable finalizable objects and then running `__del__` once on remaining unfinalized instances (bounded to pre-shutdown entries).

**Measured memory reclamation (Apple clang 21 arm64, `/usr/bin/time -l`, before GC vs after GC vs `python3`):**

| Workload | Baseline RSS | GC RSS (footprint) | `python3` RSS | Baseline -> GC time |
|---|---|---|---|---|
| `fib_100k` (`a, b = b, a + b` × 100k) | 421.1 MB | 17.9 MB (17.3 MB) | 13.0 MB | 0.414 s -> 0.312 s |
| `fact_20k` (`x *= i` for 1..20000) | 294.5 MB | 26.2 MB (25.5 MB) | 13.1 MB | 0.409 s -> 0.395 s |
| `pow_mul_200k` (`x = 3**200000; x*x`) | 2.0 MB | 2.3 MB (1.7 MB) | 13.3 MB | 0.344 s -> 0.329 s |
| `str_churn` 1× / 10× (interior slices) | 21.0 MB / — | 9.8 MB / 9.8 MB | 12.8 MB / 13.0 MB | 0.246 s -> 0.295 s / 0.282 s |
| `sbuf_churn` 1× / 10× (`+=` + tail slice) | 20.8 MB / — | 6.2 MB / 10.5 MB | 12.8 MB / 12.8 MB | 0.227 s -> 0.269 s / 0.309 s |
| `list_int` 1× / 10× (`RT_LIST_INT`) | 124.2 MB / — | 9.8 MB / 17.8 MB | 13.1 MB / 13.1 MB | 0.248 s -> 0.234 s / 0.347 s |
| `container` 1× / 10× (dict/set/tuple) | 275.7 MB / — | 10.8 MB / 10.8 MB | 12.9 MB / 12.9 MB | 0.271 s -> 0.267 s / 0.480 s |
| `cycle` 1× / 10× (2-node class cycles) | 6.4 MB / — | 6.0 MB / 14.0 MB | 13.1 MB / 13.1 MB | 0.217 s -> 0.282 s / 0.300 s |
| `gen_clo` 1× / 10× (closures + gens) | 35.0 MB / — | 10.5 MB / 10.5 MB | 12.9 MB / 12.9 MB | 0.236 s -> 0.308 s / 0.384 s |

**Measured speed (`bench/compare.py --runs 7 --rerun 31 --threshold 5`, baseline vs GC, Apple clang 21 arm64, 0 regressions > 5%):** `class_particles` -6.3% min / -6.8% med, `string_append` -13.0% min / -15.0% med, `lib_calls` -4.4%, `genexp_any_all` -3.7%, `list_int_ops` -2.9%, `value_untyped` -2.3%, `float_mandel` -2.0%, `string_index` -1.7%, `value_tree` -0.6%, `int_collatz` -0.1%, `micro_int_checks` +0.1%, `micro_recursion_guard` +0.1%, `recursion_fib` +0.9%, `micro_try_heavy` +1.0%, `genexp_reduce` +3.0%, `list_dict_sieve` +4.2%.

Tests: `tests/run/gc_big_churn.py`, `tests/run/gc_str_sbuf_slices.py`, `tests/run/gc_containers_stress.py`, `tests/dynamic/gc_cycles_closures_gen.py`, `tests/dynamic/gc_del_finalizer.py`, and `tests/multi/gc_split_roots/`.

## File I/O, `time`, and initial `_thread` (later upgraded to free-threaded POSIX threads)

Native C11 + POSIX cores added for modules that are C in CPython, unlocking CPython 3.15's own `Lib/io.py`, `Lib/reprlib.py`, and `Lib/heapq.py` unmodified alongside `open()`, `time`, `_thread`, `_collections`, `atexit`, and `gc`:

* **File I/O (`runtime/rt_core_io.inc`, `Builtin.Open`, `sys.stdin`/`stdout`/`stderr`, `print(..., file=..., flush=...)`):** implements `_IOBase`, `_RawIOBase`, `_BufferedIOBase`, `_TextIOBase` (exposed in `NATIVE_BASES` so `Lib/io.py`'s ABC subclasses inherit from them directly), `FileIO`, `BufferedReader`, `BufferedWriter`, `BufferedRandom`, `BufferedRWPair`, `BytesIO`, `TextIOWrapper`, `StringIO`, `IncrementalNewlineDecoder`, `open()`, `open_code()`, `text_encoding()`, `DEFAULT_BUFFER_SIZE` (`131072`), `UnsupportedOperation` (deriving from `OSError` and `ValueError`), and `BlockingIOError`. `TextIOWrapper` reuses `runtime/rt_bytes.inc`'s `by_codec`/`rt_str_encode`/`by_decode` codecs and error handlers with incremental UTF-8/UTF-16/UTF-32 boundary buffering and universal newline translation. `FileIO` flushes `out_buf` before writing to fd 1 or 2 so `print()` and `sys.stdout.write()` stay ordered. `rt_finish()` runs `rt_atexit_run()`, `rt_io_flush_std()`, `rt_gc_shutdown()`, and `out_flush()` in order.
* **GC finalization for open file handles:** `FileIO`, `Buffered*`, and `TextIOWrapper` define `__del__`, which `class_ready` marks with `RT_CLS_HAS_DEL`. Inner streams hold a non-traced XOR-masked `wrapper_tag` pointing to their outer wrapper (`Buffered*` / `TextIOWrapper`), cleared on `close()`/`detach()`, so if an outer wrapper and inner `FileIO` die in the same GC cycle, `FileIO.__del__` flushes outer wrappers before closing the OS fd (never closing `stdin`/`stdout`/`stderr` or double-closing). `io_std_streams` is scanned as a static GC root.
* **`time` (`runtime/rt_core_time.inc`):** POSIX `clock_gettime`, `clock_getres`, `nanosleep`, `gmtime_r`, `localtime_r`, `mktime`, `strftime`, `asctime`, `ctime`, `tzset`, timezone attributes (`timezone`, `altzone`, `daylight`, `tzname`), pure-C11 `strptime`, and `struct_time` deriving from `rt_type_tuple` via `rt_pobj` (giving `isinstance(t, tuple)`, indexing, slicing, equality, and hashing natively).
* **Single-threaded `_thread` (`runtime/rt_core_thread.inc`), `_collections` (`runtime/rt_core_collections.inc`), `atexit` (`runtime/rt_core_atexit.inc`), and `gc` (`runtime/rt_core_gc.inc`):** `_thread` supplies `allocate_lock`, `LockType`/`lock`, `RLock`, `_local` (in `NATIVE_BASES`), `get_ident`, `error` (`RuntimeError`), and `TIMEOUT_MAX`; `_collections` supplies `deque`, `defaultdict` (dict subclass with `__missing__`), `_count_elements`, and `_tuplegetter`; `atexit` runs LIFO callbacks on `rt_finish()`; `gc` hooks `gc.collect()` directly into `rt_gc_collect()`.
* **Supporting compiler/runtime fixes:** `ck_sys_used_early` handles imported stdlib modules importing `sys` before the main file's `import sys`; builtin classes report `__module__ == "builtins"` (`runtime/rt_obj.inc`, unlocking `reprlib`); `rt_iter_reversed` checks `__reversed__` on `RT_T_OBJ`; `posix.unlink`/`remove` added; walrus `:=` inside functions of imported modules and Lib-to-Lib `lazy import` supported.

Tests: `tests/dynamic/io_open_text_binary.py`, `tests/dynamic/io_streams_and_errors.py`, `tests/dynamic/native_time.py`, `tests/dynamic/native_thread_and_stdlib.py`.

## Dynamic evaluation (`eval`, `exec`, `compile`)

`eval(source, /, globals=None, locals=None)`, `exec(source, /, globals=None, locals=None, *, closure=None)`, and `compile(source, filename, mode, flags=0, dont_inherit=False, optimize=-1)` are implemented as an opt-in, plain-ISO-C11 39th runtime translation unit (`runtime/rt_core_eval.c` + `runtime/rt_core_eval.inc`, registered in `src/cache.odin` `RT_UNITS` and included in `runtime/rt.c`):

* **Reachability gating and zero unused cost:** `eval`, `exec`, and `compile` are resolved lazily as fallback builtins (`ck_eval_symbol`), so user shadowing (`def eval(...)`, `eval = ...`, local/parameter names) remains ordinary user code. Whole-program pruning (`src/prune.odin`) drops unreachable functions before emission, and `src/emitter.odin` emits `rt_reg_mod__eval()` and `rt_eval_fn_val()`/`rt_exec_fn_val()`/`rt_compile_fn_val()` only when a call, first-class value read, or `builtins` module reference is actually reachable. `runtime/rt_core_builtins.inc` exposes them via plain C11 hooks (`rt_eval_val_hook`, `rt_exec_val_hook`, `rt_compile_val_hook` in `runtime/rt_base.c`), so programs without reachable dynamic evaluation pull in zero bytes of `rt_core_eval.o` (`print(1)` stays ~51 KB stripped).
* **Four-stage extensible C11 architecture (`runtime/rt_core_eval.inc`):**
  1. **Lexer:** indentation stack (`INDENT`/`DEDENT`), implicit line joining inside `()[]{}`, comments, line/column tracking for `SyntaxError`/`IndentationError`, arbitrary-precision integers via `rt_big` (dec/hex/oct/bin with underscores), floats, `str`/`bytes` literals (single/double/triple-quoted, raw, standard escapes, adjacent concatenation), and brace-aware PEP 498 / PEP 701 f-strings (nested quotes, nested f-strings, raw/multiline f-strings).
  2. **Recursive-descent / Pratt Parser -> Typed GC-safe AST:** tagged `EvNode` and `EvPattern` arenas allocated on Canopy's GC heap, covering full Python expressions and statements including f-strings (`!s`/`!r`/`!a`, `=` debug specifiers, dynamic nested format specs), list/set/dict comprehensions and generator expressions, `yield`/`yield from`, soft-keyword structural pattern matching (`match`/`case`, PEP 634), and `async def`/`await`/`async for`/`async with`. Cleanly separates parsing/analysis from execution so `compile()` produces reusable `code` objects (`rt_type_code`, shared with `types.CodeType`, exposing `co_filename`, `co_name`, `co_qualname`, `co_varnames`, `co_freevars`, `co_cellvars`, `co_names`, `co_firstlineno`, etc.) for `'eval'`, `'exec'`, and `'single'` modes.
  3. **Scope / Symbol Analysis Pass:** resolves locals, `global`, `nonlocal`, closure cells (`rt_cell_*`), `__class__` cells for `super()`, comprehension scopes (`EV_SCOPE_COMP`) with PEP 572 walrus-target routing to the enclosing non-comprehension scope, and generator/coroutine/async-generator detection (desugaring generator expressions into lazy generator functions with eager outer-iterable evaluation).
  4. **Direct `rt_val` Evaluator + Resumable Bytecode VM (`EvBC`):** non-resumable code executes directly over the AST on Canopy's `rt_val`, `rt_dict`, `rt_cls`, `rt_exc`, `rt_sig`, `rt_val_format`, and `rt_with_*` runtime helpers with zero duplicate object model or marshaling. Functions defined inside `eval`/`exec` produce real `rt_func` callables (with full `rt_sig` parameter binding), and classes produce real `rt_class` objects (via `rt_cls_prepare` and metaclass invocation) usable directly from compiled code (including `collections.namedtuple`). Generators (`yield`/`yield from`), generator expressions, coroutines (`async def`/`await`/`async for`/`async with`), and async generators compile from the resolved AST into a compact plain-C11 stack-based resumable bytecode VM (`EvBC`) backed directly by Canopy's `rt_gen_class`, `rt_coro_class`, and `rt_agen_class` (`runtime/rt_gen.inc`), supporting `.send()`, `.throw()`, `.close()`, `StopIteration.value`, `yield from` delegation, `try`/`finally` and `with`/`async with` unwinding, and seamless interop with compiled generators and coroutines.

Tests: `tests/dynamic/eval_exprs.py`, `tests/dynamic/eval_exec_stmts.py`, `tests/dynamic/eval_closures_classes.py`, `tests/dynamic/eval_compile_and_builtins.py`, `tests/dynamic/eval_shadowing.py`, `tests/dynamic/eval_unreachable_gating.py`, `tests/dynamic/eval_errors.py`, `tests/dynamic/eval_fstrings.py`, `tests/dynamic/eval_comprehensions.py`, `tests/dynamic/eval_generators.py`, `tests/dynamic/eval_match.py`, `tests/dynamic/eval_async.py`, and `tests/dynamic/stdlib_collections_functools.py`.

## Complex numbers (`complex` and `cmath`)

First-class `complex` support and the native `cmath` stdlib core, implemented in plain ISO C11 (zero C99 `_Complex` or compiler extensions):

* **Runtime unit (`runtime/rt_complex.c`, `runtime/rt_complex.inc`):** `RT_T_COMPLEX` values hold a GC-allocated `rt_complex` (`double re, im`) and are decoupled behind the `rt_complex_ops` hook table so programs that never construct a complex number dead-strip the entire translation unit. Supports imaginary literals (`1j`, `2.5J`), `complex(re, im)` and `complex(s)` string parsing (including `__complex__`, `__float__`, and `__index__`), arithmetic (`+`, `-`, `*`, `/`, `**`, unary `+`/`-`) with CPython overflow/division-by-zero semantics, `abs(z)`, exact CPython equality and hashing (`CX_HASH_IMAG = 1000003`, matching `int`/`float` equality and hashes), `repr`/`str`/`format` specs, `.real`/`.imag`/`.conjugate()`, and Python subclassing (`class MyComplex(complex): ...`).
* **Native `cmath` core (`runtime/rt_core_cmath.c`, `runtime/rt_core_cmath.inc`, `NATIVE_MODULES` entry `"cmath"`):** decoupled via `rt_reg_mod_cmath()` so programs that never import `cmath` link zero bytes of it. Implements `acos`, `acosh`, `asin`, `asinh`, `atan`, `atanh`, `cos`, `cosh`, `exp`, `isclose`, `isfinite`, `isinf`, `isnan`, `log`, `log10`, `phase`, `polar`, `rect`, `sin`, `sinh`, `sqrt`, `tan`, `tanh`, and the constants `pi`, `e`, `tau`, `inf`, `infj`, `nan`, `nanj` with C99 Annex G / CPython special-value tables.

Tests: `tests/dynamic/complex_literals_ctor.py`, `tests/dynamic/complex_arith_pow_abs.py`, `tests/dynamic/complex_cmp_hash_repr_fmt.py`, `tests/dynamic/complex_attrs_errors_subclass.py`, and `tests/dynamic/native_cmath.py`.

## Scientific third-party library support (`mpmath`, `_contextvars`, and language parity)

End-to-end compilation and execution of pure-Python third-party scientific libraries (`mpmath` 1.3.0 at arbitrary precision, matching CPython byte-for-byte) is backed by one additional plain-ISO-C11 native stdlib core and targeted compiler/runtime completions:

* **Native `_contextvars` core (`runtime/rt_core_contextvars.c`, `runtime/rt_core_contextvars.inc`, `NATIVE_MODULES` entry `"_contextvars"`):** implements `ContextVar`, `Context`, `Token` (`Token.MISSING`), and `copy_context()` with per-context snapshot isolation and re-entrancy guards, unlocking unmodified CPython `Lib/contextvars.py` and `Lib/warnings.py`. Decoupled via `rt_reg_mod__contextvars()` so programs that never import `_contextvars` link zero bytes of it.
* **Language and runtime completions:** slices inside tuple subscripts (`g[:, 0]`, `g[1:3, ::2]`) emitting `rt_slice_new()` with `slice.__repr__`, `slice.__eq__`, and Python 3.12+ `slice.__hash__`; generator expressions inside comprehensions (`[(x + i for i in range(2)) for x in range(3)]`, preserving CPython late-binding and first-iterable scope); `sum(iterable, start=0)` (positional and `start=` keyword, rejecting `str`/`bytes`/`bytearray` start); `zip(*iterables, strict=False)` via `rt_zip_val()`; `math.sinh`, `math.cosh`, `math.tanh`, `math.frexp`, and `math.ldexp`; `sys.hash_info`, `sys.float_info`, `sys.flags`, and `sys.__dict__`; `type` / `type[X]` annotations; `*args`-only class methods; runtime-class promotion for redefined methods; unmangled `__name__`/`__qualname__` on decorated imported functions; runtime module `__file__`/`__dict__`/`sys.modules[__name__]`/`globals()` and `sys.version_info` guard folding; function-level C-extension deferral and Lib-form parity for third-party packages (`ld_pos_is_lib_or_tp`) while preserving strict diagnostics on user-root files.

Tests: `tests/dynamic/subscript_tuple_slice.py`, `tests/dynamic/genexp_in_comp.py`, `tests/dynamic/sum_start.py`, `tests/dynamic/native_contextvars.py`, `tests/dynamic/mpmath_compiler_fixes.py`, and `multi/third-party-mpmath-patterns` in `tests/run_tests.py`.

## Stdlib expansion, Python 3.14/3.15 language features, and runtime `typing`

At this milestone, the runtime expanded to 51 plain-ISO-C11 translation units (`RT_UNITS`) and 29 registered native stdlib cores (`NATIVE_MODULES`) (at HEAD: 63 `RT_UNITS` + 7 on-demand `EXT_RT_UNITS` backing 48 `NATIVE_MODULES`), keeping `print(1)` minimal while compiling unmodified CPython 3.15 `Lib/` modules across numeric, text, introspection, CLI, and concurrency domains:

* **PEP 750 template strings (`t"..."`) and `string.templatelib` (`runtime/rt_tstr.c`, `runtime/rt_tstr.inc`):** parser, checker, emitter, and isolated runtime unit implementing `Template` and `Interpolation` objects (`strings`, `interpolations`, `values`, `value`, `expression`, `conversion`, `format_spec`, `+` concatenation, iteration, equality, and `repr`), decoupled so programs without t-strings link zero bytes of `rt_tstr.o`.
* **Additional Python 3.12–3.15 language & runtime features:** `\N{...}` named Unicode escapes in string literals; generator expressions inside `lambda` bodies; PEP 526 annotated attribute and subscript assignments (`self.x: T = v`, `d[k]: T = v`); zero-argument `super()` inside nested closures; first-class `super()` objects (`rt_super_new` / `rt_super_new_v` with `__thisclass__`, `__self__`, `__self_class__`, `__repr__`, and MRO attribute/method dispatch); Python private name mangling (`__name` -> `_ClassName__name`) across static and runtime classes, nested classes, methods, parameters, match patterns, and `__slots__`; shadowed builtin names as class bases (e.g., `class slice(...): ...; class Index(slice): ...`); runtime `__match_args__` lookup (`rt_match_args`) and exception traceback attributes; PEP 695 type parameter syntax (`def f[T](...):`, `class C[T]:`, `type X[T] = ...`) and PEP 560 `__mro_entries__`; cross-module native module import isolation (preventing shared unmangled globals across imported modules); and `posix` extensions (`O_NOFOLLOW`, `O_DIRECTORY`, `O_NOCTTY`, `O_SYNC`, `O_DSYNC`, `unlink`, `remove`, `access`, `chmod`, `symlink`, `lseek`, `listdir`, `terminal_size`).
* **Eight additional isolated plain-ISO-C11 native cores (bringing `NATIVE_MODULES` to 29):**
  * `unicodedata` (`rt_core_unicodedata.c`, `unicodedata_tables.h`): full Unicode character database (`lookup`, `name`, `category`, `bidirectional`, `combining`, `east_asian_width`, `mirrored`, `decimal`, `digit`, `numeric`, `decomposition`, `normalize`, `is_normalized`, `UCD`, `ucd_3_2_0`).
  * `_struct` (`rt_core_struct.c`): `Struct`, `calcsize`, `pack`, `pack_into`, `unpack`, `unpack_from`, `iter_unpack`, and `error` (unlocking unmodified `Lib/struct.py`).
  * `_string` (`rt_core_string.c`): `formatter_parser` and `formatter_field_name_split` (unlocking unmodified `Lib/string/__init__.py` and `string.Formatter`).
  * `_tokenize` (`rt_core_tokenize.c`): `TokenizerIter` (unlocking unmodified `Lib/tokenize.py` and `Lib/linecache.py`).
  * `_imp` (`rt_core_imp.c`): import-machinery lock, frozen/builtin queries, and source hashing.
  * `_signal` (`rt_core_signal.c`): POSIX signal constants, handlers, `signal`, `getsignal`, `raise_signal`, `strsignal`, `valid_signals`, `alarm`, `pthread_sigmask`, and interval timers (unlocking unmodified `Lib/signal.py`).
  * `_opcode` (`rt_core_opcode.c`, `opcode_tables.h`): CPython 3.15 opcode metadata and `stack_effect` (unlocking unmodified `Lib/opcode.py` and `Lib/dis.py`).
  * `_typing` (`rt_core__typing.c`): `TypeVar`, `ParamSpec`, `TypeVarTuple`, `ParamSpecArgs`, `ParamSpecKwargs`, `TypeAliasType`, `Generic`, `Union`, `NoDefault`, plus annotation helpers, unlocking unmodified CPython `Lib/typing.py` at runtime.
* **Newly unlocked unmodified CPython `Lib/` modules:** `decimal` (via `_pydecimal`), `fractions`, `tempfile`, `typing`, `struct`, `string`, `string.templatelib`, `tokenize`, `linecache`, `opcode`, `dis`, `signal`, `unicodedata`, `gettext`, `argparse`, `timeit`, and `threading` (single-threaded primitives: `Lock`, `RLock`, `Event`, `Condition`, `Semaphore`, `local`, `current_thread`, `active_count`, `excepthook`), along with full `mpmath` 1.3.0 arbitrary-precision transcendentals, quadrature, root finding, matrices (`det`, `lu_solve`, `eigh`), and interval arithmetic.

Tests: `tests/dynamic/cls_private_mangling.py`, `tests/dynamic/cls_shadowed_builtin_base.py`, `tests/dynamic/super_value.py`, `tests/dynamic/stdlib_timeit_argparse_threading.py`, plus the Wave 3 `tests/dynamic/` coverage for t-strings, `\N{...}`, `_struct`, `_string`, `_tokenize`, `_imp`, `_signal`, `_opcode`, `unicodedata`, `_typing`/`typing`, `decimal`, `fractions`, and `tempfile`.

## Introspection, systems stdlib cores, and end-to-end SymPy 1.14.0

At this milestone, the runtime reached 62 standalone plain-ISO-C11 translation units (including 41 `rt_core_*.c` units) backing 40 registered native stdlib cores (at HEAD: 63 `RT_UNITS` + 7 on-demand `EXT_RT_UNITS` = 70 standalone units, 49 `rt_core_*.c`, 48 `NATIVE_MODULES`), while keeping `print(1)` minimal:

* **Introspection, subprocess, binary-serialization, and FFI-free `ctypes` native cores (plain ISO C11):**
  * `array` (`rt_core_array.c`, `rt_core_array.inc`): typed C arrays (`b/B/u/w/h/H/i/I/l/L/q/Q/f/d`), `frombytes`/`tobytes`/`fromlist`/`tolist`, slicing, concatenation/repetition, and `typecodes`.
  * `_warnings` (`rt_core_warnings.c`, `rt_core_warnings.inc`): `warn`, `warn_explicit`, `filters`, `_defaultaction`, `_onceregistry`, and `_filters_mutated` (unlocking unmodified `Lib/warnings.py`).
  * `marshal` (`rt_core_marshal.c`, `rt_core_marshal.inc`): `dumps`, `loads`, `dump`, `load`, and `version` (unlocking unmodified `Lib/importlib/`).
  * `select` (`rt_core_select.c`, `rt_core_select.inc`): POSIX `select`, `poll`, `PIPE_BUF`, and poll constants (unlocking unmodified `Lib/selectors.py` and `Lib/subprocess.py`).
  * `_posixsubprocess` (`rt_core_posixsubprocess.c`, `rt_core_posixsubprocess.inc`): `fork_exec` with descriptor inheritance/closing, working directory, environment, and process groups (unlocking unmodified `Lib/subprocess.py`).
  * `_ast` (`rt_core_ast.c`, `rt_core_ast.inc`, `rt_core_eval_ast.inc`): all 126 CPython 3.15.3 AST node classes and bidirectional `compile(..., PyCF_ONLY_AST)` / `compile(ast_node, ...)` round-tripping (unlocking unmodified `Lib/ast.py` including `ast.unparse` and `ast.literal_eval`, `Lib/annotationlib.py`, and `Lib/inspect.py`).
  * Pure-ISO-C11 `_ctypes` (`rt_core_ctypes.c`, `rt_core_ctypes.inc`): zero `libffi` dependency; scalar C types, `sizeof`, `alignment`, `addressof`, `byref`, `pointer`/`POINTER`, `cast`, `Structure`/`Union`/`Array`, and buffers (unlocking unmodified `Lib/ctypes/`; dynamic `CDLL`/`dlopen` and non-builtin `CFuncPtr` foreign calls raise `NotImplementedError`).
  * POSIX I/O and terminal cores (`termios`, `fcntl`, `_socket` in `rt_core_termios.c`, `rt_core_fcntl.c`, `rt_core_socket.c`): unlocking unmodified `Lib/tty.py`, `Lib/pty.py`, and `Lib/socket.py`.
* **End-to-end SymPy 1.14.0 compilation and runtime completions:** Unmodified SymPy 1.14.0 compiles ahead-of-time (690 modules) and runs with byte-for-byte stdout and exit-code parity against CPython across symbolic algebra (`expand`, `factor`, `simplify`, `cancel`, `apart`, `gcd`, `Poly`), calculus (`diff`, `integrate`, `limit`, `series`), solvers (`solve`, `linsolve`, `nonlinsolve`, `dsolve`), symbolic matrices (`Matrix`, `det`, `inv`, `eigenvals`, `rref`), parsing and high-precision evaluation (`sympify`, `parse_expr`, `.evalf(30)` via `mpmath`, `lambdify`), and number theory (`primefactors`, `factorint`, `totient`, `isprime`). Key compiler and runtime completions supporting this milestone:
  * **Exact-case module discovery (`src/modules_load.odin`):** `ld_dir_cache` caches exact-case directory entries in `ld_find_in`/`ld_find_ext_in`, matching CPython `importlib` on case-insensitive macOS APFS so `from sympy.physics.units import UnitSystem` and `from sympy.polys.domains import PolynomialRing` do not collide with `unitsystem.py` or `polynomialring.py`.
  * **Runtime-class hashing and dict-bucket parity (`runtime/rt_obj.inc`, `runtime/rt_cont.inc`, `runtime/rt_cont.c`, `runtime/rt_cls.inc`, `runtime/rt_payload.inc`):** `rt_obj_hash` checks both `m->slots` and runtime-class `m->extra` (`ntab`) for `__hash__`, `__eq__`, and `__hash__ = None` (including big-int return values), `object.__hash__` returns the identity hash without recursing, and `dict_key_hash` hashes via `mix64((uint64_t)py_hash(key))` so equal `int`/`float`/custom-object/tuple keys always share dict buckets.
  * **Descriptor protocol on special methods and callable-instance keyword calls (`runtime/rt_obj.inc`):** `call_special` / `call_special_kw` honor `@staticmethod`, `@classmethod`, `@property`, `RT_FUNC_NOBIND`, and custom `__get__` descriptors on dunder lookups (`One.__neg__`, etc.), and `rt_call_kw` dispatches `RT_T_OBJ` `__call__`.
  * **Stdlib and language edge-case completions:** `slice.indices(length)`, `str.maketrans`, full `set`/`frozenset`/`str` bound-method and builtin `__iter__` protocol tables, `itertools.{combinations,combinations_with_replacement,zip_longest,groupby}`, `dict()`/`dict.update()` from arbitrary iterables, `__index__` in `range()` and sequence/bytes repetition, `__class__` on functions/bound methods, `function.__globals__`, compiled `__code__.co_varnames`/metadata, `sys._getframe()` `f_back`/`f_locals` with class-body namespace stack, `ForwardRef.__forward_code__`, `exec("from math import *")` and `__all__` support in `rt_core_eval.inc`, `__import__` builtin, PEP 563 `from __future__ import annotations` stringified class-body `__annotations__`, PEP 3135 implicit `__class__` cell, `del param`, first-class `min`/`max` with `*args/**kwargs`, custom `divmod` return types, reassigned `*args`/`**kwargs` parameters, decorated `__new__` runtime-class promotion, `typing.TYPE_CHECKING` guard folding, dynamic-module `@overload`/redefined `def` hoisting, and checker scalability (`ck_flow_base` bitset rebasing, binary-search `unit_of_pos`, `ck_methods_by_name` index).

Tests: `tests/dynamic/itertools_comb_zipl_groupby.py`, `tests/dynamic/del_param.py`, `tests/dynamic/minmax_star_value.py`, `tests/dynamic/cls_dunder_class_and_ellipsis.py`, `tests/dynamic/pep563_future_annotations.py`, `tests/dynamic/set_bound_methods_and_maketrans.py`, `tests/dynamic/builtin_import.py`, `tests/dynamic/cls_descriptor_dunders_and_kwcall.py`, `tests/dynamic/slice_indices_dict_iter_divmod.py`, `tests/dynamic/func_class_index_iter_protocol.py`, `tests/dynamic/cls_hash_and_dict_bucket_parity.py`, and `tests/dynamic/star_param_reassign_deco_new_eval_math.py`.

### Textual 8.2.8 Milestone A (headless `app.run_test()` & stdlib/third-party parity)

Canopy compiles and runs unmodified `.venv` `rich`, `markdown_it`, `pygments`, `linkify_it`, CPython 3.15.3 `asyncio`, `pickle`, `email.message`, and nontrivial headless Textual 8.2.8 apps (`async with app.run_test() as pilot:`, 0 OS threads) with exact stdout parity:

* **GC stack-base anchor (`rt_run_main`):** `runtime/rt_base.c` introduces `rt_run_main(void (*fn)(int, char **), int argc, char **argv)` which anchors `volatile uintptr_t stack_anchor`, initializes the GC stack base above the entry frame, and invokes `canopy_main` through a `volatile` function pointer so `-O2` inlining cannot place live locals outside the conservative stack scan (fixing `tests/dynamic/dyn_codec_charmap.py`). `rt_gen_init_props` (`runtime/rt_gen.inc`) registers `rt_gen_class`/`rt_coro_class`/`rt_agen_class` via `rt_class_init` before populating `cls->extra`.
* **Native module & protocol completions:** `itertools.batched(iterable, n, *, strict=False)` (`runtime/rt_core_itertools.inc`), `_thread.lock._at_fork_reinit()`, `RLock._at_fork_reinit()`, and `RLock.locked()` (`runtime/rt_core_thread.inc`), `posix.{geteuid,getgid,getegid,isatty}` (`runtime/rt_core_posix_fs.inc`), `codecs.CodecInfo` tuple-subclass fallback from `_codecs.lookup()` and keyword arguments on `str.encode`/`bytes.decode`/`bytearray.decode`/`codecs.encode`/`codecs.decode` (`runtime/rt_core_codecs.inc`, `runtime/rt_meth.inc`), `str`/`bytes`/`bytearray` subclass unwrapping across `re` input and match slicing (`runtime/rt_core_sre.inc`), `code.replace(**kwargs)` + `CO_ITERABLE_COROUTINE` (`@types.coroutine`) on `rt_gen`, and 1-argument `dir(obj)` / `__dir__` / `super().__dir__()` (`runtime/rt_suggest.inc`, `runtime/rt_obj.inc`, `src/builtins_f3.odin`, `src/prune.odin`).
* **Class, descriptor & introspection protocols:** PEP 649 `__annotate__` evaluation for `__annotations__` on classes and functions (`runtime/rt_obj.inc`, `runtime/rt_cls.inc`, `runtime/rt_core__typing.inc`), metaclass `__call__` dispatched via `rt_call_special_kw` so non-descriptor callables (`TypedDict`'s `__call__ = dict`) do not bind `cls`, static-class descriptor `__set_name__` via `__canopy_set_names` / `rt_class_set_names` and custom method decorator runtime-class promotion (`src/parser.odin`, `src/rtclass.odin`), unified `GetSetDescriptorType` / `MemberDescriptorType` with `__name__`/`__objclass__` and `function.__get__` slot so `inspect.getattr_static` and `inspect.signature` work on callable instances, and `eval` `super()` delegating to `rt_super_new_v`.
* **PEP 572 walrus in comprehensions & dynamic module loading:** Walrus expressions (`:=`) inside list/set/dict/genexp comprehensions bind in the enclosing scope with 0-iteration `Maybe_Unbound` flow merging and PEP 572 error checks (`src/walrus.odin`, `src/checker.odin`, `src/modules_load.odin`). `self_replaced` modules live-sync bindings into `sys.modules[__name__]`; compiled modules sync via setjmp-free `__canopy_mod_set`; `importlib.import_module` falls back via `__canopy_import` -> `rt_mod_run_lazy` -> `ev_dyn_import` without pulling `_bootstrap_external` into monolithic builds; and `RT_CLS_MODULE` enables PEP 562 module `__getattr__` in `attr_lookup_impl`.

Tests: `tests/dynamic/itertools_batched.py`, `tests/dynamic/thread_lock_reinit_locked.py`, `tests/dynamic/dir_obj_protocol.py`, `tests/dynamic/codecs_codecinfo_kwargs.py`, `tests/dynamic/walrus_comprehension.py`, `tests/dynamic/types_coroutine_code_replace.py`, `tests/dynamic/stdlib_pickle_email.py`, `tests/dynamic/class_protocol_mA.py`, and `tests/multi/mod_self_replace_pep562/main.py`.

### Runtime attribute & MRO lookup optimizations (CPU Waves 1–2) and frozen `importlib` aliases

Plain-ISO-C11 runtime optimizations eliminate the dominant attribute/MRO/name-lookup overhead observed in SymPy 1.14.0 profiles while keeping `print(1)` at ~51 KB stripped:

* **Cached `rt_name` hashes and prehashed `ntab` dict lookups (`runtime/rt.h`, `runtime/rt_cont.inc`, `runtime/rt_obj.inc`):** `rt_name_intern` caches CPython SipHash-1-3 `py_hash`, dict probe hash `dict_hash`, `RT_NMF_*` classification bitflags, and `RT_WK_*` well-known name IDs on every interned `rt_name`. `dict_find_name`/`dict_lookup_name`/`dict_set_name`/`dict_delete_name` probe dict-backed `ntab` namespaces with `n->dict_hash` and check interned `rt_str *` pointer equality before falling back to `memcmp` or `rt_val_eq` (preserving exact semantics for non-interned equal string keys and `str`-subclass keys).
* **Pre-interned well-known names, startup `canopy_nm[]` table, and O(1) dispatch (`runtime/rt_obj.inc`, `runtime/rt_cls.inc`, `runtime/rt_bytes.inc`, `runtime/rt_meth.inc`, `runtime/rt_payload.inc`, `src/emitter.odin`):** `rt_wk_init` pre-interns 63 hot dunder/attribute names into `rt_wk_names[]`; `cls_builtin_attr`, `cls_super_fallback`, `rt_builtin_class_attr`, and `class_find` tail dispatch via `n->wk` / `n->flags`; `bm_tab` (256-slot hash table with per-type bitmasks) replaces the 91-entry linear `bm_find`/`name_in` scan; `pl_id_tab` replaces `pl_id_of`'s linear scan; and `emc_name` indexes into a single startup-interned `canopy_nm[N]` table instead of calling `rt_name_c(...)` on every attribute access.
* **Single-pass `obj_find`, versioned GC-safe MRO lookup cache, and inline `class_ready` (`runtime/rt_obj.inc`, `runtime/rt_internal.h`, `runtime/rt_payload.inc`):** `obj_mro_lookup` resolves and classifies class attributes in one MRO pass (retaining `shadowed_by_desc` so subclass `__slots__` descriptors shadow superclass data descriptors as in CPython), `class_ready` uses a `static inline` fast path (`rt_class_ready_inline`) and records `RT_CLS_HAS_FIELDS`, `pl_base_kind` caches its result in `c->ready` (`RT_CLS_PL_READY`), and a 4096-entry direct-mapped `mro_cache` keyed by `(cls, name, mode)` with global 64-bit `mro_epoch` accelerates `obj_find`, `class_find`, `mro_method`, and `rt_obj_hash`. Every class-mutation path calls `rt_mro_cache_invalidate()`, and `mro_cache` is not a GC root—`mro_cache_gc_clear` is registered via `rt_gc_add_sweep_hook` so GC never retains dead dynamic classes or suppresses `__del__`.
* **Frozen `importlib` aliases & Lib global-reassigned `def` lifting (`src/modules_load.odin`, `src/condefs.odin`, `src/emitter.odin`):** `ld_frozen_alias` maps `_frozen_importlib` -> `importlib._bootstrap` and `_frozen_importlib_external` -> `importlib._bootstrap_external` (unblocking unmodified `Lib/zipimport.py`, `Lib/pkgutil.py`, and `Lib/pydoc.py`), `p_lift_def`/`ld_declare_lib_func_globals` lift CPython Lib top-level `def`s reassigned via `global`, and `em_flag_name` reserves generated names against `inst.cname` to prevent C symbol collisions.

Tests: `tests/dynamic/mro_cache_invalidation.py` and `tests/dynamic/zipimport_pkgutil_pydoc.py`.

### Modular core runtime split, 8-byte NaN-boxed `rt_val`, Hidden Classes & Polymorphic ICs (Waves 1–2)

Core runtime `.inc` files are split into focused single-responsibility modules with zero link or binary-size overhead, `rt_val` is represented as an 8-byte NaN-boxed value paired with decoupled 64-bit `rt_pint` slots, and dynamic instances use V8/PyPy-style Hidden Classes (`rt_shape` / `rt_shape_bag`) guarded by 128-byte 4-way polymorphic inline caches in plain portable ISO C11:

* **Modular core runtime split (`runtime/rt_base.c`, `runtime/rt_gc.c`, `runtime/rt_val.c`, `runtime/rt_meth.c`, `runtime/rt_obj.c`, `src/cache.odin`):** `rt_gc.c` includes `rt_gc_alloc.inc` (16 KiB BiBOP page layout, 3-pool allocator, large objects, write barriers, dirty static root registration), `rt_gc_mark.inc` (Go Green Tea-style page-local FIFO marking, 15 exact `RT_GCK_*` tracers, conservative stack scanning, dirty/live root scanning), and `rt_gc_sweep.inc` (minor/major collection, empty-page recycle cache, sweep, weak hooks, `__del__` finalizers, `rt_gc_stats`). `rt_meth.c` pairs `rt_dunder.inc` with `rt_meth.inc`. `rt_obj.c` includes `rt_attrnames.inc`, `rt_name_cls.inc` (interned names, `rt_wk`, classes, MRO, descriptors/metaclasses), `rt_shape.inc` (Hidden Classes and compact `rt_shape_bag` storage), `rt_inst.inc` (instances, attribute lookup/store, globals), `rt_call.inc` (functions, closures, bound methods, call dispatch), `rt_ic.inc` (128-byte shape-guarded 4-way inline caches), `rt_sig.inc`, `rt_descr.inc`, and `rt_suggest.inc` (including `rt_dirnames.inc`).
* **8-byte NaN-boxed `rt_val` & decoupled 64-bit `rt_pint` (`runtime/rt.h`, `src/emitter.odin`, `src/callbind_emit.odin`, `src/genexp.odin`):** `typedef struct rt_val { uint64_t bits; } rt_val;` (`_Static_assert`: `sizeof(void *) == 8`, `sizeof(rt_val) == 8`, `sizeof(rt_dict_entry) == 24`, `sizeof(rt_set_entry) == 16`, `sizeof(rt_obj) == 16`; `sizeof(ntab_ent) == 16`, `sizeof(rt_bound) == 16`). Statically-typed `int` slots use the decoupled 16-byte register-passed pair `typedef struct { rt_int i; rt_big *big; } rt_pint;` (`big == NULL` for the full 64-bit `int64_t` range with zero 48-bit pack/unpack overhead), and `RT_LIST_INT` lists accelerate `for x in xs: acc += x` via `em_for_list_int_sum` -> `rt_list_sum_i64`. `rt_val` bit planes (with `RT_DBL_OFFSET = 0x0005_0000_0000_0000ULL`, expanded from `0x0004` when Plane 4 `RT_T_PYOBJ` was added for `--pybridge`):
  * `0x0000`: 48-bit two's-complement signed `RT_T_INT` (`[-2^47, 2^47 - 1]`). All-zero bits (`{0}`) represent integer `0` (non-pointer), making C zero-initialization (`{0}`/`calloc`/`memset(0)`) safe by construction. Values outside `[-2^47, 2^47 - 1]` promote seamlessly to `RT_T_BIG` via `rt_big_from_i64`, and 64-bit consumers use `rt_big_to_i64` / `rt_val_i64`.
  * `0x0001`: immediates (`RT_T_BOOL` `False`/`True` distinct from `int`, `RT_T_NONE`, `RT_SET_NULL`, `RT_T_DUMMY`).
  * `0x0002`..`0x0004`: zero-dereference O(1) tagged 8-byte-aligned 48-bit pointers (bits `47..3` address + bits `2..0` subtag: `STR`, `LIST`, `DICT`, `TUPLE`, `OBJ`, `CLASS`, `FUNC`, `VIEW` on plane `0x0002`; `RANGE`, `BOUND`, `SET`, `BIG`, `BYTES`, `BYTEARRAY`, `MEMVIEW`, `COMPLEX` on plane `0x0003`; opt-in `RT_T_PYOBJ` on plane `0x0004`). `rt_val_is_ptr(v)` checks `((v.bits >> 48) - 2u) <= 2u`, `rt_val_ptr(v)` is `(void *)(uintptr_t)(v.bits & RT_PTR_MASK)`, and every `rt_val_is_<type>(v)` is one bitmask and compare.
  * `0x0005`..`0xFFFC`: IEEE-754 `double` converted via strict-aliasing-free ISO C11 `memcpy`, with all NaNs canonicalized to `±0x7FF8_0000_0000_0000ULL` (preserving NaN sign without triggering sNaN FP traps) before adding `RT_DBL_OFFSET`, so arbitrary `struct.unpack('d', ...)` NaN payloads can never spoof tagged values while `-0.0`, `±inf`, and subnormals are preserved losslessly.
* **V8/PyPy-style Hidden Classes (`runtime/rt_shape.inc`):** `struct rt_obj { rt_class *cls; void *extra; };` stays 16 bytes (`_Static_assert(sizeof(rt_obj) == 16)`). `ob->extra` is either `NULL` (zero dynamic attributes) or an `rt_shape_bag *` allocated in GC Pool 0 with `RT_GCK_TUPLE` (exact `rt_val` tracing via `_Static_assert`-verified layout alignment with `rt_tuple`: `cap` at offset 0, `shape` at offset 8, `slots[]` at offset 16). Shape nodes (`rt_shape`) form a permanent, immutable transition tree rooted at `rt_shape_root` (`id == 0`) in chunked plain-C arenas (`RT_SHAPE_ARENA_CHUNK = 256`, zero GC pressure, never dangling), with a single-edge `child0` fast path, hash-table overflow edges, lazy lookup index (`idx` built after 4 lookups when `nslots > 8`), and BiBOP-aligned bag capacities (`2, 4, 6, 8, 12, 18, 26, 38, 54, 64`). An instance transitions transparently to dictionary mode (`bag->shape == &rt_shape_dict_mode`, `id == 1`, `bag->cap == 1`, `bag->slots[0] = rt_val_dict(d)`) on `delattr`, live `ob.__dict__` exposure/replacement, or hitting safety caps (`RT_SHAPE_MAX_SLOTS = 64`, `RT_SHAPE_MAX_BRANCH = 64`, `RT_SHAPE_ROOT_MAX_BRANCH = 1024`, `RT_SHAPE_MAX_TOTAL = 65536`).
* **128-byte shape-guarded 4-way polymorphic inline caches (`runtime/rt.h`, `runtime/rt_ic.inc`):** `rt_attr_ic`, `rt_setattr_ic`, and `rt_call_ic` each hold 4 entries with `_Static_assert(sizeof(...) == 128)` (exactly 2 cache lines) and 2-bit round-robin eviction (`e[0].next`). Each entry guards on `cls` and `ep_shape = ((uint64_t)epoch32 << 32) | shape_id` (combining global `rt_mro_epoch` and `rt_shape.id` into one 64-bit check). `rt_val_getattr_ic` specializes 9 active kinds (`FIELD`, `SHAPE_SLOT`, `CLASS_VAL`, `PROPERTY`, `BOUND`, `CLS_VAL`, `PROPERTY_ENV`, `PROPERTY_CALL`, `DICT_MODE`); `rt_val_setattr_ic` specializes 3 active kinds (`FIELD`, `SHAPE_SET`, `SHAPE_ADD` with `next_shape` transition); and `rt_val_call_method_ic` specializes 7 active kinds (`DIRECT`, `FUNC`, `NOBIND`, `CLASSMETHOD`, `SHAPE_SLOT`, `CLS_NOBIND`, `CLS_CLASSMETHOD`). All IC tables are registered via `rt_gc_register_ic_tables` and dirty/live-tracked via `rt_gc_{aic,cic,sic}_dirty`.
* **Static ISO C11 initializers & GC hardening:** Static `rt_slot` and `rt_cattr` tables use `rt_func *init_fn` (`RT_SLOT_FN`/`RT_CATTR_FN`) materialized once in `class_ready` to avoid non-portable pointer-to-integer casts in static initializers under `-pedantic-errors`. Conservative stack/root scanning (`gc_scan_range`/`gc_mark_ptr` in `rt_gc_mark.inc`) unmasks NaN-boxed pointer words (`(w >> 49) == 1u`); exact tracing (`gc_mark_val_ctx`) uses a single `rt_val_is_ptr(v)` check; and GC root/write-barrier fixes cover `sre_match_defaults` (`rt_core_sre.inc`), `oserr_slots` (`rt_exc.inc`), and `dict_alloc` (`rt_cont.inc`).

Tests: `tests/dynamic/nanbox_val_edges.py`, `tests/big_check.py`, and `tests/edge_check.py`.

## Opt-in libpython bridge (`--pybridge`)

Canopy supports an opt-in CPython runtime bridge behind `--pybridge` (with optional `--pybridge-python <path>`) so programs that import third-party C-extension wheels (such as `numpy 2.5.5`) or unimplemented stdlib C extensions can execute them via embedded `libpython`, while user `.py` code and pure-Python modules continue compiling ahead-of-time to ISO C11 (architecture diagram in `docs/pybridge-architecture.design.json`).

* **Strict opt-in isolation & default build invariance (`src/main.odin`, `src/pybridge.odin`, `src/cbuild.odin`, `runtime/rt.c`, `runtime/rt_pybridge.c`):** Default builds (without `--pybridge`) never compile `runtime/rt_pybridge.c`, never include `<Python.h>`, and never link `libpython`, preserving ~52 KB macOS / ~69 KB Linux stripped `print(1)` binaries, strict `-std=c11 -pedantic-errors` portability, and existing `try/except ImportError` fallback semantics. `runtime/rt_pybridge.c` and its `#include` in `runtime/rt.c` are guarded by `#ifdef CANOPY_WITH_PYBRIDGE`.
* **Target Python discovery & per-Python object caching (`src/pybridge.odin`, `src/cbuild.odin`):** `pybridge_init` resolves the target Python interpreter from `--pybridge-python`, `$VIRTUAL_ENV/bin/python3`, or `python3` on `PATH` and queries `sysconfig` for `INCLUDEPY`, `LIBDIR`, `LDLIBRARY`, framework metadata, `base_prefix`, and `sys.path`. `pybridge_link_flags` emits platform framework/dylib link flags plus `-Wl,-rpath,<LIBDIR>` so compiled binaries run with zero `DYLD_LIBRARY_PATH` / `LD_LIBRARY_PATH` setup. `queue_runtime_jobs` compiles and caches `rt_pybridge.o` only when `--pybridge` is active, folding the target Python fingerprint into the cache key so switching between a `.venv` Python (e.g. 3.13.5) and system Python (e.g. 3.15.3) never collides.
* **Three-way module classification & import rewriting (`src/modules_load.odin`, `src/frontend_par.odin`, `src/checker.odin`, `src/emitter.odin`):** When `--pybridge` is enabled, `ld_is_bridged_top` and `ld_pkg_has_ext` classify native Canopy cores and pure-Python modules as AOT-compiled C11, while binary extensions (`.so`/`.pyd`) and third-party packages containing binary extensions (such as `numpy`) are lowered by `ld_emit_pybridge_binds` into runtime calls to `rt_pybridge_import` / `rt_pybridge_from` (supporting `import pkg`, `import pkg as alias`, `import pkg.sub`, `from pkg import name`, `from pkg.sub import name`, and `from pkg import *` narrowed via `pybridge_star_exports` and referenced names). `emit_c` emits `rt_pybridge_configure` at startup to set `PyConfig.executable` and configure the embedded `sys.path`. When `--pybridge` is enabled, `TY_VALUE` rich comparisons emit `rt_val_richcmp` (preserving array-valued results like `arr > 2.0`), and dynamic method/attribute/`abs()` dispatch accepts arbitrary bridged objects.
* **Minimal `RT_T_PYOBJ` hook & thread-safe CPython bridge (`runtime/rt.h`, `runtime/rt_internal.h`, `runtime/rt_gc_*.inc`, `runtime/rt_pybridge.inc`):** `RT_T_PYOBJ` (`20`) occupies NaN-boxing Plane 4 (`RT_TAG_PYOBJ = RT_PTR_TAG_BITS(4, 0)`, with `RT_DBL_OFFSET = 0x0005_0000_0000_0000ULL` and `rt_val_is_ptr` checking `((v.bits >> 48) - 2u) <= 2u`). Core runtime files hold only surgical checks dispatching through a nullable `const rt_pybridge_ops_t *rt_pybridge_ops` pointer table (`NULL` in default builds). `pyb_ensure_init` lazily initializes CPython on first bridged import with `install_signal_handlers = 0` (`Py_InitializeFromConfig` / `Py_InitializeEx(0)`) followed immediately by `PyEval_SaveThread()`, and every CPython C-API call is bracketed by `PyGILState_Ensure()` / `PyGILState_Release()`.
* **GC finalization, bidirectional marshaling, callbacks & exceptions (`runtime/rt_pybridge.inc`):** `rt_pyobj` handles live on an intrusive GC-tracked list; GC Phase 3 (`pyb_gc_sweep`) unlinks unreachable handles without touching CPython APIs and queues their `PyObject *` pointers for Phase 5 (`pyb_drain_dead`), which releases them under one GIL acquisition. `pyb_rt_to_py` / `pyb_py_to_rt` marshal exact builtins (`None`, `bool`, `int`/`rt_big`, `float`, `complex`, `str`, `bytes`/`bytearray`, `list`, `tuple`, `dict`, `set`) using `*_CheckExact` so C-extension scalars and objects (`numpy.ndarray`, `numpy.float64`, etc.) remain opaque `RT_T_PYOBJ` handles with exact CPython `repr`/methods. Canopy callables cross into Python via GC-rooted `CanopyCallableObject` proxies (`pyb_cb_call`), which release the GIL while executing Canopy code and bridge exceptions in both directions. `pyb_raise_from_pyerr` always releases the GIL before `rt_raise_val` (`longjmp`) and preserves exact Python exception subclass names and MRO bases (such as `numpy.linalg.LinAlgError(ValueError)`).

Tests: `tests/test_pybridge.py`.

## Native FFI: on-demand libffi `ctypes.CDLL` and native `_cffi_backend` (no `--pybridge`)

`ctypes.CDLL`/`CFUNCTYPE` and CFFI (hence `pyray`/`raylib`) run without `libpython`. Both cores are on-demand `EXT_RT_UNITS` entries in `src/cache.odin` (like `_ssl`): a program that never imports them compiles and links nothing of them, so `print(1)` stays ~51 KB stripped and links only `libSystem.B.dylib` (no `libffi`, no `libpython`, no `_cffi_backend` symbols).

<!-- dowel:claim key=design_cffi_struct_layout kind=derived_fact supports=entity-0cad1afb82c221f6,entity-cda3e95243747404 -->
* **`ctypes` over libffi (`runtime/rt_core_ctypes.{c,inc}`):** `dlopen`/`CDLL`/`CFuncPtr` foreign calls go through `ffi_call` with the declared `argtypes`/`restype`/`errcheck`, variadic calls via `ffi_prep_cif_var`, by-value `Structure` arguments/returns, `use_errno`, and `CFUNCTYPE` callbacks through `ffi_closure`. `libffi` is probed lazily by `src/ext_probe.odin` (`ffi.h`) and linked only when the program references `rt_reg_mod__ctypes(`.
* **`_cffi_backend` (`runtime/rt_core_cffi_backend.{c,inc}`):** a native ISO C11 (`dlfcn.h` + `ffi.h`) implementation of the CFFI backend module: `CType`/`CField`/`CData`, `CLibrary`/`Lib`, `FFI` and the compiled-FFI object, the `new_*_type` constructors, `complete_struct_or_union`, `newp`/`cast`/`typeof`/`sizeof`/`alignof`/`typeoffsetof`/`string`/`buffer`/`from_buffer`/`memmove`/`gcp`/`callback`/`new_handle`/`from_handle`, and `_init_cffi_1_0_external_module` for precompiled API-mode extensions. Unmodified `cffi/*.py`, `raylib/*.py` and `pyray/*.py` are compiled by canopy against it; nothing of cffi/raylib/pyray is hand-ported to C. Struct layout, alignment and offsets follow the C rules, and libffi `ffi_type`s are built lazily per ctype.
* **Precompiled CFFI 1.0 extensions (`raylib._raylib_cffi`):** `ld_is_cffi_ext` (`src/modules_load.odin`) classifies a `.so`/`.pyd` as a CFFI 1.0 extension (it contains `_init_cffi_1_0_external_module` and imports `_cffi_backend`) when `--pybridge` is off. The loader synthesizes the module source (`_cffi_m = _cffi_cb._load_ext(<module>, <path>, "PyInit_<leaf>")`, then `ffi = _cffi_m.ffi`, `lib = _cffi_m.lib`) and a `<ext>.lib` pseudo-module whose names are copied from the `lib` object at run time (a dynamic-attribute module, below). `_load_ext` calls `dlopen` and `PyInit_*`, which resolves its `Py*` imports against the shim. Other (non-CFFI) C extensions are still refused with the `--pybridge` hint.
* **Py shim (`runtime/rt_core_cffi_shim.c`):** `PyInit_*` of a CFFI extension imports `_cffi_backend` and calls `_init_cffi_1_0_external_module` with a descriptor, using a small set of CPython API symbols (`_Py_NoneStruct`, `_Py_Dealloc`, `PyObject_Malloc`/`Calloc`/`Realloc`/`Free`, `PyImport_ImportModule`, `PyObject_CallMethod`, `PyArg_UnpackTuple`, `PyBool_FromLong`, `PyLong_*`, `PyFloat_*`, `PyErr_*`, `PyEval_SaveThread`/`RestoreThread`, `Py_FatalError`). The shim defines them over canopy values (`CFFI_SHIM_EXPORTS` in `src/cache.odin`). It is a separate translation unit compiled without `-fvisibility=hidden`, and only when a CFFI extension is reachable: the linker is given `-Wl,-exported_symbol,_<Name>` (macOS) or `-Wl,--export-dynamic-symbol=<Name>` (Linux, with `-ldl`) for exactly those names, and on macOS the final strip is `strip -x` because the default `strip` removes the exported symbols. Under `--pybridge` the shim is not built or linked (real `libpython` provides them).
* **Threads:** `PyEval_SaveThread`/`RestoreThread` in the shim map to the runtime blocking-region enter and leave so a blocking foreign call cooperates with the GC and safepoints; mutable backend globals are guarded when `rt_threads_active`.

<!-- dowel:claim key=design_relocatable_dynlib_resolution kind=derived_fact supports=entity-fd010b309a92ec7f,entity-616dfd6a703095f5,entity-d6a0a3f618cb2486,entity-fd79045d31efd4ab,entity-c7410b39f57aec33,entity-1741174f1661dcad -->
**Relocatable dynamic-library resolution & executable-relative linker rpaths (`runtime/rt_core_cffi_backend.inc`, `runtime/rt_core_ctypes.inc`, `src/cbuild.odin`, `src/main.odin`, `src/modules_load.odin`):** `rt_cffi_load_ext` resolves the running executable directory portably (`_NSGetExecutablePath` + `realpath` on macOS; `readlink("/proc/self/exe", ...)` on Linux) and searches in order: (1) `CANOPY_LIB_DIR` (colon-separated directories), (2) `<exe_dir>`, (3) `<exe_dir>/lib`, (4) `<exe_dir>/../lib`, (5) `<exe_dir>/../Frameworks`, and (6) the build-time `.so` path as last fallback. Within each directory it probes `<pkg_rel>` (when `mod_name` has `.`), `<basename>`, `<leaf>.so`, and on macOS `<leaf>.dylib`; if a candidate file exists and `dlopen()` fails it immediately raises `ImportError` with the real `dlerror()` (no masking), sets `mod.__file__` (and the synthetic extension module's `__file__`) to the actual resolved path, and registers the module in `sys.modules`. At link time, `append_default_rpaths` embeds deduplicated executable-relative rpaths into every compiled executable (`-Wl,-rpath,@executable_path`, `@executable_path/lib`, `@executable_path/../lib`, `@executable_path/../Frameworks` on macOS; `-Wl,-rpath,$ORIGIN:$ORIGIN/lib:$ORIGIN/../lib` on Linux), deduplicated against `--pybridge` and external library rpaths. For bare library names (no `/`), `ctypes.CDLL` (`ct_fn_dlopen`) and `cffi.FFI.dlopen` (`cffi_fn_load_library`) call standard `dlopen()` first (which honors `LC_RPATH` on macOS) and only fall back to `CANOPY_LIB_DIR` and the executable-relative directories when `dlopen()` returns `NULL`. Packaging/copying shared libraries remains the user's responsibility.

Tests: `tests/dynamic/native_ctypes_cdll.py` (differential), `tests/test_native_cffi.py` over `tests/ffi/` (`native_cffi_backend.py` and `native_pyray_headless.py` byte-compared with CPython, `window_app_import_as.py` and `window_app_star.py` compile-only, plus self-contained CFFI relocation across all layouts with build-time `.so` deleted, `ctypes.CDLL`/`cffi.FFI.dlopen` rpath & `CANOPY_LIB_DIR` resolution, and simulated headless `pyray` `.app/Contents/Frameworks/` bundle loading; every binary must link no `libpython`), and `tests/run_tests.py`/`tests/portable_native.py` (`rt_core_cffi_backend` and `rt_core_cffi_shim` in `EXT_UNITS`, strict `-std=c11 -pedantic-errors -Wall -Wextra -Werror`).

## Dynamic module attributes

<!-- dowel:claim key=design_dyn_module_attrs_detect kind=derived_fact supports=entity-762d515a7457987a -->
A module that mutates its own namespace at import time (`setattr(__import__(__name__), n, v)`, `setattr(sys.modules[__name__], n, v)`, `globals()[n] = v`, `vars()[n] = v`, `__dict__.update(...)`, or `from <dynamic module> import *`) cannot be resolved statically. `ld_detect_dyn_attr_mods` (`src/modules_load.odin`) marks such modules (`has_dyn_attrs`, `sync_mod_obj`, propagated across star imports). For them an attribute or `from` import of a name the compiler cannot see is looked up on the module object at run time instead of being a compile-time fatal, and a missing name still raises `AttributeError`, `ImportError` or `NameError` as in CPython. `globals()[k] = v` in a dynamic module writes the module `__dict__` (`rw_assign_target`, `rw_expr`). Dead-code pruning stays sound: every function of a dynamic module stays reachable and names are synced to the module object after each top-level statement (`ld_collect_sync_items`, which also syncs statically bound names star-imported from a dynamic module). Rejecting a non-CFFI C extension tells the user to pass `--pybridge`; third-party `try/except ImportError` imports still take the `except` branch.

Tests: `tests/multi/dyn_module_attrs`, `tests/multi/dyn_module_star`, `tests/multi/reject_c_module_pybridge_hint`.

## On-demand TLS/HTTPS core (`_ssl`)

Canopy implements CPython 3.15.3's `_ssl` (`runtime/rt_core_ssl.{c,inc}`) and `_hashlib` (`runtime/rt_core_hashlib.{c,inc}`) native cores using modern OpenSSL 3+/4 APIs, plus the lightweight pure-C11 `_scproxy` core (`runtime/rt_core_scproxy.{c,inc}`), unlocking unmodified CPython `Lib/ssl.py`, `Lib/hashlib.py`, `Lib/http/client.py` (`HTTPSConnection`), and `Lib/urllib/request.py` with zero link or binary-size overhead for programs that do not import them.

* **On-demand OpenSSL compilation & linking (`src/cache.odin`, `src/cbuild.odin`, `runtime/rt.h`, `runtime/rt.c`):** `rt_core_ssl` (`CANOPY_WITH_SSL`, `pkg-config openssl`, fallback `openssl@3` + `-lssl -lcrypto`) and `rt_core_hashlib` (`CANOPY_WITH_HASHLIB`, `pkg-config libcrypto`, fallback `openssl@3` + `-lcrypto`) live in `EXT_RT_UNITS` and are compiled and linked ONLY when `_ssl` or `_hashlib` appears in `em_native_mods`. Programs that do not import them (such as `print(1)`) compile zero bytes of either unit, include zero OpenSSL headers (`rt_ssl_ctx_obj` keeps `void *ssl_ctx` opaque in `runtime/rt.h`), and link zero OpenSSL shared libraries. `append_unique_flags` deduplicates external link flags when both `_ssl` and `_hashlib` are active, and `runtime/rt.c` guards both includes behind `#ifdef CANOPY_WITH_SSL` / `#ifdef CANOPY_WITH_HASHLIB` for single-TU builds.
* **OpenSSL 3+/4 `_ssl` core (`runtime/rt_core_ssl.{c,inc}`, `src/native.odin`):** Implements the CPython 3.15.3 exception hierarchy (`SSLError(OSError)`, `SSLZeroReturnError`, `SSLWantReadError`, `SSLWantWriteError`, `SSLSyscallError`, `SSLEOFError`, and `SSLCertVerificationError(SSLError, ValueError)` with `.library`, `.reason`, `.verify_code`, `.verify_message`), `_SSLContext` (registered in `NATIVE_BASES` so unmodified `class SSLContext(_SSLContext)` subclasses it directly, with real `rt_property_new` descriptors supporting `super(SSLContext, SSLContext).<prop>.__set__`), `_SSLSocket` (socket poll-based timeouts, non-blocking WANT_READ/WANT_WRITE, SNI, hostname/IP verification via `X509_VERIFY_PARAM`, `getpeercert` binary DER and parsed X.509 dict, ALPN, `cipher`, `shared_ciphers`, `version`, `pending`, `shutdown`, verified/unverified certificate chains), `MemoryBIO`, `SSLSession`, `Certificate`, version/option/verify/TLSVersion/alert constants, `get_default_verify_paths`, `txt2obj`/`nid2obj`, `RAND_bytes`/`RAND_status`/`RAND_add`, `get_sigalgs`, and `__del__` GC cleanup of `SSL_CTX*`/`SSL*`/`BIO*`/`SSL_SESSION*`/`X509*`. Uses modern OpenSSL 3+/4 APIs (`TLS_*_method`, `SSL_get1_peer_certificate`, `X509_STORE_get1_objects`, `ASN1_STRING_get_length`/`ASN1_STRING_length`, `EVP_MD_fetch`, `EVP_MAC_fetch`) so it compiles warning-free under `-std=c11 -pedantic-errors -Wall -Wextra -Werror` against both OpenSSL 3 and OpenSSL 4.
* **Stdlib enablers (`runtime/rt_bytes.inc`, `runtime/rt_cls.inc`, `runtime/rt_core_sys.inc`, `src/modules_load.odin`, `src/walrus.odin`):** Adds built-in `idna` codec (ASCII + RFC 3492 Punycode) for `SSLContext._encode_hostname`, wraps user-defined `__new__` as an implicit `staticmethod` in `cls.__dict__` (required by `enum._simple_enum` for `http.HTTPStatus`), adds `sys.flags.thread_inherit_context`, enables module-level walrus expressions and dynamic `globals()`-populated attributes on Lib modules (unlocking `Lib/hashlib.py`), removes `io` and `urllib` from `LD_LAZY_UNCOMPILABLE` (replacing with lazy `http.cookiejar` and `ftplib`), and adds pure-C11 `_scproxy` for macOS `urllib.request`.

Tests: `tests/dynamic/stdlib_ssl_bio.py`, `tests/dynamic/stdlib_https_loopback.py`, and `tests/dynamic/stdlib_hashlib.py`.

## On-demand data and XML cores (`_sqlite3`, `pyexpat`)

Canopy implements CPython 3.15.3's `_sqlite3` (`runtime/rt_core_sqlite3.{c,inc}`) and `pyexpat` (`runtime/rt_core_pyexpat.{c,inc}`) native C cores with on-demand system/Homebrew linking, unlocking unmodified CPython `Lib/sqlite3/`, `Lib/xml/parsers/expat.py`, `Lib/xml/etree/ElementTree.py`, and `Lib/plistlib.py` with zero binary-size, compile-time, or shared-library overhead for programs that do not import them.

* **On-demand external-library runtime units (`src/cache.odin`, `src/cbuild.odin`, `src/main.odin`, `runtime/rt.h`, `runtime/rt.c`):** `EXT_RT_UNITS` (`Ext_Rt_Unit`) declares optional runtime translation units backed by external libraries (`rt_core_sqlite3` for `_sqlite3` via `pkg-config sqlite3` / `-lsqlite3`; `rt_core_pyexpat` for `pyexpat` via `pkg-config expat` / `-lexpat`). `queue_runtime_jobs` compiles, caches, and links an `EXT_RT_UNITS` entry only when its native module appears in `em_native_mods`. In single-TU amalgamation builds (`runtime/rt.c`, `--emit-c`, `tests/portable_native.py`), `#include "rt_core_sqlite3.c"` and `#include "rt_core_pyexpat.c"` are guarded by `#ifdef CANOPY_WITH_SQLITE3` and `#ifdef CANOPY_WITH_PYEXPAT`, so programs such as `print(1)` compile zero bytes of either unit and link zero external libraries.
* **`_sqlite3` native core (`runtime/rt_core_sqlite3.{c,inc}`, `src/native.odin`, `src/modules_load.odin`):** Implements `Connection`, `Cursor`, `Row`, `Blob`, `PrepareProtocol`, the full DB-API exception hierarchy (`Error`, `Warning`, `InterfaceError`, `DatabaseError`, `DataError`, `OperationalError`, `IntegrityError`, `InternalError`, `ProgrammingError`, `NotSupportedError`, with `sqlite_errorcode`/`sqlite_errorname` and `Connection` attributes), `SQLITE_*` result/authorizer/limit/dbconfig constants and `SQLITE_KEYWORDS`, `connect`, `complete_statement`, `enable_callback_tracebacks`, `register_adapter`/`register_converter`/`adapt`/`adapters`/`converters` (`PARSE_DECLTYPES`/`PARSE_COLNAMES`), positional (`?`) and named (`:name`) parameter binding, `execute`/`executemany`/`executescript`, `fetchone`/`fetchmany`/`fetchall` and cursor iteration, transaction control (`commit`/`rollback`/`close`, `with conn:`, `in_transaction`, `isolation_level`, `autocommit`, `total_changes`), `row_factory`/`text_factory`, `create_function`/`create_aggregate`/`create_window_function`/`create_collation`, `set_authorizer`/`set_progress_handler`/`set_trace_callback`, `getlimit`/`setlimit`, `getconfig`/`setconfig`, `serialize`/`deserialize`, `backup`, `blobopen`, and `iterdump`. Every Python callback runs inside an `rt_try`/`RT_SETJMP` barrier and reports errors back to SQLite without unwinding across `libsqlite3`, and statement/blob handles are reference-counted so `__del__` finalization across `Connection`/`Cursor`/`Blob` never double-frees. Removing `"warnings"` from `LD_LAZY_UNCOMPILABLE` lets unmodified `Lib/sqlite3/dbapi2.py` compile its function-level `from warnings import warn`.
* **`pyexpat` native core (`runtime/rt_core_pyexpat.{c,inc}`, `src/native.odin`, `src/modules_load.odin`):** Implements `ParserCreate`, `XMLParserType`, `ExpatError`/`error` (`.code`, `.lineno`, `.offset`), `ErrorString`, `EXPAT_VERSION`, `version_info`, `native_encoding`, `features`, `XML_PARAM_ENTITY_PARSING_*`, the `pyexpat.errors` (`codes`, `messages`, `XML_ERROR_*`) and `pyexpat.model` (`XML_CTYPE_*`, `XML_CQUANT_*`) submodules, `Parse`/`ParseFile`/`SetBase`/`GetBase`/`ExternalEntityParserCreate`/`GetInputContext`/billion-laughs & allocation-tracker/reparse-deferral methods, `buffer_text`/`buffer_size`/`buffer_used`/`ordered_attributes`/`specified_attributes`/`namespace_prefixes`/`intern` and position/error properties, all 22 standard handlers, and single-byte `XML_SetUnknownEncodingHandler`. Each libexpat callback catches Python exceptions via `rt_try`/`RT_SETJMP`, stores the exception on the parser object, stops parsing with `XML_StopParser(p, XML_FALSE)` (never longjmping across `libexpat`), and re-raises after `XML_Parse` returns; `__del__` frees `XML_Parser` handles safely. Extending `ld_expand_global_enum` (`src/modules_load.odin`) to expand functional `enum.Enum(...)` + `globals().update(Cls.__members__)` exports `plistlib.FMT_XML` and `plistlib.FMT_BINARY` from unmodified `Lib/plistlib.py`, and removing `"xml"` from `LD_LAZY_UNCOMPILABLE` unlocks unmodified `Lib/xml/parsers/expat.py` and `Lib/xml/etree/ElementTree.py`.

Tests: `tests/dynamic/stdlib_sqlite3.py`, `tests/dynamic/stdlib_pyexpat.py`, `tests/dynamic/stdlib_elementtree.py`, and `tests/dynamic/stdlib_plistlib.py`.

## On-demand compression cores (`zlib`, `_bz2`, `_lzma`)

Canopy implements CPython 3.15.3's `zlib` (`runtime/rt_core_zlib.{c,inc}`), `_bz2` (`runtime/rt_core_bz2.{c,inc}`), and `_lzma` (`runtime/rt_core_lzma.{c,inc}`) native C11 cores with on-demand system/Homebrew linking, unlocking unmodified CPython 3.15.3 `Lib/gzip.py`, `Lib/bz2.py`, `Lib/lzma.py`, `Lib/compression/{zlib,gzip,bz2,lzma}.py`, `Lib/zipfile/`, and `Lib/tarfile.py` while imposing zero compile, binary-size, or shared-library overhead on programs that do not import them.

* **On-demand discovery, compilation & linking (`src/cache.odin`, `src/cbuild.odin`, `src/main.odin`, `runtime/rt.h`, `runtime/rt.c`, `tests/portable_native.py`):** `rt_core_zlib` (`CANOPY_WITH_ZLIB`, `pkg-config zlib`, fallback `-lz`), `rt_core_bz2` (`CANOPY_WITH_BZ2`, `pkg-config bzip2`, fallback `-lbz2`), and `rt_core_lzma` (`CANOPY_WITH_LZMA`, `pkg-config liblzma`, Homebrew `xz` prefix + `-llzma`) live in `EXT_RT_UNITS` alongside the sibling external-library cores. Each unit is compiled (passing `-D<define>` plus discovered `-I` flags) and linked (passing discovered `-L`/`-l` flags) only when its module name appears in `em_native_mods`. Programs that do not import them (such as `print(1)`) compile zero bytes of those units and link zero compression libraries (`otool -L` lists only `libSystem.B.dylib`). Single-TU `--no-split` / `--emit-c` builds guard the three includes in `runtime/rt.c` behind `#ifdef CANOPY_WITH_ZLIB`, `#ifdef CANOPY_WITH_BZ2`, and `#ifdef CANOPY_WITH_LZMA`, and `runtime/rt_core_lzma.c` guards `<lzma.h>` behind `#ifdef CANOPY_WITH_LZMA` so header-free `-fsyntax-only` checks pass cleanly.
* **`zlib` core (`runtime/rt_core_zlib.{c,inc}`):** Exports `rt_reg_mod_zlib` with CPython 3.15.3's `compress`, `decompress`, `compressobj`, `decompressobj`, `_ZlibDecompressor` (used by `Lib/gzip.py`), `crc32`, `adler32`, `crc32_combine`, `adler32_combine`, `error`, `__doc__`, and all 22 `ZLIB_*`/`Z_*`/`MAX_WBITS`/`DEFLATED`/`DEF_MEM_LEVEL`/`DEF_BUF_SIZE` constants. Supports streaming `compress`/`flush`/`copy`/`__copy__`/`__deepcopy__`/`decompress`, `zdict`, `max_length`, `unused_data`, `unconsumed_tail`, `eof`, `needs_input`, exact GC tracing (`RT_CLS_GC_EXACT`) with `rt_gc_wb_val` write barriers, and `__del__` stream cleanup (`deflateEnd`/`inflateEnd`).
* **`_bz2` core (`runtime/rt_core_bz2.{c,inc}`):** Exports `rt_reg_mod__bz2` with `BZ2Compressor(compresslevel=9)` (`compress`, `flush`, handling empty `BZ_RUN` inputs and output buffer boundaries without triggering libbzip2 `BZ_PARAM_ERROR`) and `BZ2Decompressor` (`decompress(data, max_length=-1)` with `eof`, `needs_input`, `unused_data`), matching CPython 3.15.3 exception types (`ValueError`, `EOFError`, `OSError`, `OverflowError`, `TypeError`, `BufferError`) and `__del__` cleanup (`BZ2_bzCompressEnd`/`BZ2_bzDecompressEnd`).
* **`_lzma` core (`runtime/rt_core_lzma.{c,inc}`):** Exports `rt_reg_mod__lzma` with `LZMACompressor`, `LZMADecompressor`, `LZMAError`, `is_check_supported`, `_encode_filter_properties`, `_decode_filter_properties` (used by `zipfile` `ZIP_LZMA`), and all 28 `FORMAT_*`, `CHECK_*`, `FILTER_*`, `PRESET_*`, `MF_*`, `MODE_*` constants, supporting XZ, ALONE, AUTO, and RAW multi-filter chains (LZMA1, LZMA2, DELTA, BCJ filters) with `__del__` cleanup (`lzma_end`).
* **Stdlib enablers (`runtime/rt_bytes.inc`, `runtime/rt_gen.inc`, `runtime/rt_cls.inc`, `src/modules_load.odin`):** Adds context manager protocol (`__enter__`/`__exit__`) on `memoryview` (used by `Lib/compression/_common/_streams.py` for `bz2` and `lzma` streams), `dict`-typed `__slots__` support in `cls_fill_namespace`/`cls_slots_deny` (used by `tarfile.TarInfo`), `object.__getstate__`/`__reduce__`/`__reduce_ex__` (used by `copy.copy(TarInfo)` and general class copying), and `module.__doc__` resolution in `rw_module_attr` (used by PEP 784 `Lib/compression/{bz2,gzip,lzma,zlib}.py`). Removes `tarfile`, `zipfile`, and `zlib` from `LD_LAZY_UNCOMPILABLE` and `bz2`/`lzma` from `LD_GUARDED_C_WRAPPERS`.

Tests: `tests/dynamic/native_zlib.py`, `tests/dynamic/native_bz2.py`, `tests/dynamic/native_lzma.py`, and `tests/dynamic/stdlib_compression.py`.

## Free-threaded runtime and concurrency

Canopy executes Python threads on real OS threads with no Global Interpreter Lock (no GIL), built in plain ISO C11 (`<stdatomic.h>`) + POSIX threads (`<pthread.h>`, linking `-lpthread` on Linux/non-Darwin POSIX; macOS `libSystem` includes pthreads) so pure-Python workloads scale across CPU cores while single-threaded programs incur near-zero overhead.

* **Per-thread execution state & zero-overhead gating (`runtime/rt.h`, `runtime/rt_base.c`, `runtime/rt_exc.inc`, `runtime/rt_str.inc`):** Per-thread execution state lives in `rt_thread_state` (exception frame stack, active exception, recursion depth, string-builder/unpack scratch buffers, `contextvars` active context, per-thread `_local` dictionary, held runtime locks for exception unwinding, and per-thread GC allocation cache `mcache`). An atomic `rt_mt_active` flag stays `0` until the first worker thread spawns; while `0`, `rt_tls_get()` returns `&rt_main_tls` directly and all container, object, and inline-cache locks bypass synchronization entirely.
* **Thread-safe stop-the-world GC, safepoints & syscall detach (`runtime/rt_base.c`, `runtime/rt_gc_alloc.inc`, `runtime/rt_gc_mark.inc`, `runtime/rt_gc_sweep.inc`, `src/emitter.odin`):** Each thread registers in a doubly linked thread registry (`rt_thread_register`/`rt_thread_unregister`) and allocates small objects bump-pointer-style from its private `mcache` without contending on the global GC lock (refilling pages under `gc_lock`, with `rt_gc_mcache_release` flushing worker pages without returning unswept live pages to `gc_avail` and atomic `gc_flat_bits` preventing races with concurrent write barriers). Before a collection (`rt_stw_begin`), the collector sets `rt_gc_stw_req` and waits until every other live thread parks at `rt_gc_safepoint()` (saving its `jmp_buf` registers and stack pointer so the collector scans every thread's stack, registers, and `rt_thread_state` root fields) or is already in `RT_GC_SAFE`. Blocking OS calls (`nanosleep`, `select`, `poll`, `waitpid`, `read`, `write`, `pause`, `sigwait`, `getaddrinfo`, `accept`, `connect`, `send`, `sendto`, `recv`, and condition waits) wrap with `rt_gc_detach_enter`/`rt_gc_detach_leave` using Dekker `memory_order_seq_cst` ordering so sleeping or I/O-blocked threads never stall or deadlock GC. `em_while` emits an `rt_mt_is_active()`-gated acquire fence and `rt_gc_safepoint()` on `while` loop iterations so tight spin-waits observe cross-thread flag updates and yield cleanly to GC or `interrupt_main()`.
* **Fine-grained synchronization & lock-free seqlock inline caches (`runtime/rt_base.c`, `runtime/rt_cont.inc`, `runtime/rt_set.inc`, `runtime/rt_shape.inc`, `runtime/rt_ic.inc`, `runtime/rt_name_cls.inc`, `runtime/rt_core_collections.inc`, `runtime/rt_bytes.inc`):** Mutable shared containers (`rt_dict`, `rt_list`, `rt_set`, `collections.deque`, `bytearray`) and per-object attribute/shape transitions (`rt_obj_extra_*`, `shape_bag_to_dict`) synchronize via a 512-stripe table of reentrant locks (`rt_obj_lock`/`rt_obj_unlock`) tracked per thread so exceptions unwind held locks cleanly; global metadata (`rt_shape` transitions, `rt_name` intern table, `ntab`, `mro_cache`, `sbuf_tab`, lazy `rt_native_module` init) uses dedicated locks/atomics. The 4-way attribute and method inline caches (`rt_val_getattr_ic_mt`, `rt_val_setattr_ic_mt`, `rt_val_call_method_ic_mt`) use 64-stripe seqlocks (`rt_ic_seq`) for lock-free concurrent reads while keeping the single-threaded IC fast paths untouched.
* **Real POSIX `_thread` core (`runtime/rt_core_thread.{c,inc}`):** Replaces the single-threaded stub with OS-thread-backed `start_new_thread`, `start_joinable_thread` / `_ThreadHandle` (`ident`, `is_done`, `_set_done`, timed `join`), `get_ident`, `get_native_id`, `_get_main_thread_ident`, `_count`, `allocate_lock` / `LockType`, `RLock` (GC-detached `pthread_cond_wait`/`pthread_cond_timedwait` with lazy atomic initialization and GC sweep cleanup), real per-thread `_local` storage, `stack_size`, `daemon_threads_allowed`, `exit`, `interrupt_main`, and `_shutdown` (invoked from `rt_finish()`). Unmodified CPython 3.15.3 `Lib/threading.py` (`Thread`, `Lock`, `RLock`, `Condition`, `Event`, `Semaphore`, `Barrier`, `Timer`, `local`), `Lib/queue.py`, and `Lib/concurrent/futures/thread.py` (`ThreadPoolExecutor`) compile and run concurrently across CPU cores.
* **Interactive Textual Milestone B (`runtime/rt_core_posix_fs.inc`, `runtime/rt_core_signal.inc`, `runtime/rt_core_codecs.inc`, `runtime/rt_core.inc`, `src/modules_load.odin`):** Adds `os.get_terminal_size` via `ioctl(TIOCGWINSZ)` (`posix_get_terminal_size`), async-signal-safe `write()` pipe notification and `O_NONBLOCK` / `warn_on_full_buffer` handling in `signal.set_wakeup_fd` (`sig_c_trampoline`/`sig_set_wakeup_fd`), `RT_FUNC_NOBIND` + incomplete trailing UTF-8 trimming (`final=False`) in `_codecs`, `__dict__`/`__class__` resolution in `rt_native_attr`, nested `ld_load_guarded` (allowing `shutil` loaded inside a function to fall back cleanly on guarded `compression.zstd`), `native_stars` propagation for `from _codecs import *` / `from _signal import *`, and preserving `Lib/codecs.py` base classes on `codecs.__dict__` for dynamically imported `encodings/*` codecs. Live interactive Textual 8.2.8 `app.run()` runs in a real PTY with keystrokes, screen updates, and clean exit matching CPython.

Tests: `tests/dynamic/mt_threading_concurrency.py`, `tests/dynamic/mt_gc_churn.py`, and `tests/dynamic/native_tty_wakeup.py`.

## On-demand external-library probing (`src/ext_probe.odin`)

The 7 external-library native cores in `EXT_RT_UNITS` (`src/cache.odin`)—`zlib`, `_bz2`, `_lzma`, `_sqlite3`, `pyexpat`, `_ssl`, and `_hashlib`—are probed, compiled, and linked strictly on demand so programs that do not import them pay zero probe, compile, binary-size, or shared-library cost:

* **Lazy cached `cc -std=c11` probes (`src/ext_probe.odin`, `src/cache.odin`):** On first reachable import of an `EXT_RT_UNITS` module, `ext_probe_unit` resolves `pkg-config` / Homebrew / fallback flags (`ext_resolve_pkg_flags`), hashes `(EXT_PROBE_FORMAT = "ext-probe-1", cc fingerprint, module, resolved flags, probe C snippet)` into an on-disk cache marker `ext-<key>.probe` (pruned to `EXT_PROBE_CACHE_KEEP = 256` entries), and on a miss compiles and links the unit's minimal C11 probe snippet with the active C compiler. Positive results are cached on disk and in memory; if a subsequent C compile or link step still fails on an external header or `-l` library (`cc_log_is_ext_lib_error`), `ext_invalidate_probe_cache` evicts the stale marker immediately.
* **Actionable missing-library diagnostics & guarded fallbacks (`src/ext_probe.odin`, `src/modules_load.odin`, `src/cbuild.odin`):** An unguarded import of an unavailable external core fails at compile time with an actionable diagnostic naming the required C library, header, `pkg-config` package, tried link flags, compiler error detail, and install hint (`ext_missing_fatal_msg` / `ext_build_fail_msg`). Inside a `try`/`except ImportError` guard (in CPython `Lib/` or third-party modules), missing libraries emit one deduplicated `canopy: note:` to stderr (`ext_missing_notes_report`) and take the `except` branch cleanly.

## Linux and cross-compiler verification

Canopy's C11 runtime, generated C, on-demand external cores, and ELF linking have been verified directly on Linux (`linux/aarch64`, Debian 13 trixie, glibc 2.41) under both **GCC 14.4.0** and **Linux Clang 19.1.7** alongside macOS arm64 (**Apple Clang 21**):

* **Strict ISO C11 runtime & ELF dead-stripping:** `runtime/rt.c` and all 70 standalone runtime units (63 `RT_UNITS` + 7 `EXT_RT_UNITS`) compile with zero warnings under `-std=c11 -pedantic-errors -Wall -Wextra -Werror -O2 -ffunction-sections -fdata-sections` on both Linux GCC 14.4.0 and Linux Clang 19.1.7. Linux ELF dead-stripping (`-Wl,--gc-sections -Wl,-s -Wl,--start-group libcanopy_rt.a -Wl,--end-group -lm`) yields a stripped `print(1)` binary of **69,336 B** (GCC 14) / **69,472 B** (Clang 19) linking only `libm.so.6` and `libc.so.6` (on glibc >= 2.34, `libpthread` is merged into `libc.so.6`), compared to **52,000 B** on macOS arm64 linking only `/usr/lib/libSystem.B.dylib`.
* **Linux/glibc portability fixes:** `runtime/rt.h` defines `_POSIX_C_SOURCE 200809L`, `_XOPEN_SOURCE 700`, and `_DEFAULT_SOURCE 1` on non-Darwin Unix (with `runtime/rt_codecs.c` including `rt.h` before `codec_tables.h` so amalgamation builds define feature macros before `<features.h>`); `runtime/rt_core_pyexpat.inc` selects Expat 2.9's 64-bit line/column/byte/input-context APIs when `XML_MAJOR_VERSION/XML_MINOR_VERSION >= 2.9` to avoid `-Werror=deprecated-declarations`; `runtime/rt_core_cmath.inc` clears glibc `libm` underflow `ERANGE` unless actual overflow or domain error occurred; `src/emitter.odin` marks `range()` loop temporaries `volatile` under `em_vol_temps` (`-Werror=clobbered`) and casts `i64` bitwise XOR operands to `(rt_int)` (`-Werror=xor-used-as-pow`); `rt_native_import_star_name` (`Ld_Bind.from_star`) lets `from <native> import *` skip OS-absent platform constants (e.g. `termios.ONOEOT`, `_socket.AF_LINK`) on Linux; and `src/modules_load.odin` statically preloads `sqlite3.dump._iterdump` and `encodings.utf_8.getregentry` so standalone binaries run on hosts without CPython's `Lib/` on disk.
* **Minimal Linux probe verification:** In a minimal `debian:trixie-slim` container (`gcc` + `libc6-dev` only, no `pkg-config` and no `-dev` packages), all 7 `EXT_RT_UNITS` probe snippets fail cleanly with missing-header errors, and installing only `zlib1g-dev` passes only the `zlib` probe while the other 6 remain cleanly absent.

## Test harness and runtime hygiene

* **Strict-C11 split-TU portability harness (`tests/portable_native.py`):** Compiles emitted test programs under `-std=c11 -pedantic-errors -Wall -Wextra -Werror -O2 -lm` (plus active `CANOPY_WITH_*` external flags). Large emitted programs (`--split-kb`, default 4096 KiB; `--monolithic` opts out) build via strict split-TU compilation (`CANOPY_SPLIT_STRICT=1`) so heavy stdlib tests stay well within per-process memory limits (`--max-mem-mb`, `--timeout`, `--keep`).
* **Cross-compiler Docker matrix (`tests/portable_cc.py`):** Runs emitted programs inside Linux `gcc:14` (and `tcc`) Docker containers under `-std=c11 -pedantic-errors -Wall -Wextra -Werror -O2` with `-lpthread` and all 7 `EXT_RT_UNITS` defines/libraries enabled.
* **Opt-in bridge suite (`tests/test_pybridge.py`):** Verifies default build invariants (`~52 KB` `print(1)` with zero `libpython` linkage, `try/except ImportError` fallback), system Python `_csv`/`mmap` in split and `--no-split` modes, and `.venv` NumPy 2.5.5 differential parity.
* **Runtime table generators & symbol hygiene (`tools/`, `runtime/`):** `tools/gen_dirnames.py` generates `runtime/rt_dirnames.inc` (builtin/object/exception `dir()` tables feeding `AttributeError` suggestions in `runtime/rt_suggest.inc`) alongside `gen_attr_names.py`, `gen_codec_tables.py`, `gen_opcode_tables.py`, `gen_unicode_tables.py`, and `gen_unicodedata_tables.py`. Internal runtime helpers are kept `static` within their owning units, leaving **953** exported external symbols across the 63 core `RT_UNITS` and `runtime/rt.c` (**961** with all 7 `EXT_RT_UNITS`).
