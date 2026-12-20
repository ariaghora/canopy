# canopy

An ahead-of-time Python-to-C11 compiler targeting CPython 3.15 semantics. The design is in `docs/DESIGN.md`. Known gaps and platform caveats are listed in `docs/GAPS.md`.

## Highlights

- **Strict portable ISO C11:** Both the runtime and generated C compile cleanly under `-std=c11 -pedantic-errors -Wall -Wextra -Werror` with zero compiler extensions, verified on macOS arm64 (Apple Clang 21) and Linux aarch64 (GCC 14.4.0 and Linux Clang 19.1.7, glibc 2.41).
- **Minimal standalone binaries:** Modular split runtime (63 core units + 7 on-demand external-library units) with linker dead-stripping and default symbol stripping produces a ~52 KB stripped `print(1)` binary on macOS arm64 (`libSystem.B.dylib` only) and ~69 KB on Linux aarch64 (`libm.so.6` + `libc.so.6` only).
- **Free-threaded (no-GIL) POSIX concurrency:** Real OS threads (`<pthread.h>`), per-thread GC allocation caches, stop-the-world safepoints, syscall detaching, and fine-grained locking let unmodified CPython `threading`, `queue`, and `concurrent.futures.thread` scale across CPU cores.
- **Unmodified CPython 3.15 stdlib & pure-Python packages:** Compiles CPython's own `Lib/` `.py` files against 48 native C11 cores (41 core + 7 on-demand external cores for `zlib`, `_bz2`, `_lzma`, `_sqlite3`, `pyexpat`, `_ssl`, and `_hashlib`) along with pure-Python third-party libraries such as `mpmath`, `sympy`, `rich`, and `textual` (including live interactive PTY `app.run()`).
- **Opt-in C-extension bridge (`--pybridge`):** Optionally bridges C-extension wheels (such as `numpy`) and unimplemented stdlib C extensions via embedded `libpython` while keeping default builds 100% `libpython`-free.

## Build and install

One command, from any directory (requires `odin` and a C11 compiler; installs to `/usr/local/bin/canopy`):

```sh
sh install.sh
```

Options:

- `--prefix DIR` (or the `PREFIX` environment variable) installs to `DIR/bin/canopy` instead.
- `--uninstall` removes the installed binary.
- `--help` prints the usage.

To build directly in the repository without installing:

```sh
odin build src -out:canopy -o:speed -vet -strict-style
```

The binary embeds a snapshot of `runtime/`, so rebuild or re-run `install.sh` after changing `runtime/`. Setting `CANOPY_RUNTIME=<dir>` compiles an on-disk runtime directory instead of the embedded copy for runtime development. Compiled runtime and module objects (plus host C-library probe results) are cached in `$CANOPY_CACHE_DIR` (default `~/Library/Caches/canopy` on macOS, `$XDG_CACHE_HOME/canopy` or `~/.cache/canopy` on Linux).

## Using canopy

```
usage: canopy file.py [-o out] [--emit-c out.c | --dump-tokens | --dump-ast]
                      [--cc path] [--path dir]...
                      [--pybridge] [--pybridge-python path]
                      [-w] [-Werror] [-Wmixed]
                      [--progress | --no-progress]
                      [--no-split] [--no-strip] [--lib-notes]
```

Common invocations:

```sh
canopy prog.py                        # builds ./prog in the current directory
canopy prog.py -o out                 # builds ./out
canopy prog.py --emit-c out.c         # writes single-TU C without invoking cc
canopy prog.py --cc clang             # selects a specific C compiler (default: cc)
canopy prog.py --path ./vendor        # adds a module search directory (repeatable)
canopy prog.py --pybridge             # enables embedded libpython bridge for C extensions
canopy prog.py --pybridge-python .venv/bin/python3
canopy prog.py --no-strip             # keeps debug/symbol tables in the binary
canopy prog.py --no-split             # compiles as a single C file instead of per-module TUs
canopy prog.py -Wmixed                # warns when untyped slots widen to tagged Values
canopy prog.py -w                     # silences all warnings
canopy prog.py -Werror                # treats warnings as errors (exit 1, no output)
canopy prog.py --progress             # prints plain-line build progress (or --no-progress)
canopy prog.py --lib-notes            # lists skipped unreachable/uncompilable Lib imports
```

Without `-o` (and without `--emit-c`, `--dump-tokens`, or `--dump-ast`), the executable is named after the source file without its extension; canopy refuses to overwrite a source file with no extension unless `-o` is given. Windows is currently only a naming convention (`./prog.exe`) and has not yet been built or tested.

## Imports, stdlib, and third-party packages

Canopy supports module-level and function/block-level imports (`import a, b`, `import m as n`, `from m import x, y as z`, `from m import *`, packages with `__init__.py`, dotted imports, relative imports, `lazy import` for inert modules, and search paths via `--path` and `PYTHONPATH`).

- **CPython 3.15 stdlib:** Pure-Python stdlib modules are compiled directly from CPython's unmodified `Lib/` against 48 native C11 cores (never hand-ported to C). Supported stdlib modules include `os`, `io`, `time`, `math`, `cmath`, `random`, `json`, `re`, `enum`, `pathlib`, `shutil`, `tempfile`, `collections`, `functools`, `itertools`, `decimal`, `fractions`, `typing`, `struct`, `string`, `tokenize`, `linecache`, `opcode`, `dis`, `signal`, `unicodedata`, `gettext`, `argparse`, `timeit`, `threading`, `queue`, `concurrent.futures.thread`, `asyncio`, `selectors`, `subprocess`, `socket`, `tty`, `pty`, `ast`, `annotationlib`, `inspect`, `ctypes`, `base64`, `pickle`, `email.message`, `gzip`, `bz2`, `lzma`, `compression.{zlib,gzip,bz2,lzma}`, `zipfile`, `tarfile`, `sqlite3`, `xml.parsers.expat`, `xml.etree.ElementTree`, `plistlib`, `ssl`, `hashlib`, `http.client`, and `urllib.request`.
- **On-demand external libraries:** The 7 external-library cores (`zlib`, `_bz2`, `_lzma`, `_sqlite3`, `pyexpat`, `_ssl`, `_hashlib`) are probed lazily with the active C compiler, cached, compiled, and linked only when imported. Programs that do not import them link zero external libraries. Missing host development libraries produce actionable compile errors for unguarded imports and cleanly take `except ImportError:` fallbacks when guarded.
- **Third-party packages & `--pybridge`:** Pure-Python packages on `--path` / `PYTHONPATH` (such as `mpmath`, `sympy`, `rich`, `markdown_it`, `pygments`, and `textual`) compile ahead-of-time to C11. Packages containing C extensions (such as `numpy`) or unimplemented stdlib C modules (`_csv`, `mmap`, ...) can be run via opt-in `--pybridge` (auto-discovering `--pybridge-python`, `$VIRTUAL_ENV/bin/python3`, or `python3`).

## Concurrency

Canopy runs Python threads on real POSIX OS threads with **no Global Interpreter Lock (no GIL)** (`runtime/rt_core_thread.inc`, `runtime/rt_base.c`, `runtime/rt_gc_*.inc`). Per-thread execution state and GC allocation caches avoid global allocator contention, stop-the-world GC coordinates via thread safepoints and detached blocking syscalls, and mutable containers/objects use fine-grained striped locking with a zero-overhead single-threaded fast path (`RT_SINGLE_THREADED` when `_thread` is unused).

## Annotations and typing

Type annotations accept `int`, `float`, `bool`, `str`, `complex`, `None`, `list`, `list[X]`, `dict[K, V]`, `tuple[...]`, `set[T]`, `bytes`, `bytearray`, `memoryview`, `Union[...]`, `Optional[X]`, class names, PEP 604 unions (`X | Y` and `X | None`), and PEP 695 type parameters (`def f[T](...):`, `class C[T]:`, `type X[T] = ...`). Runtime `types.UnionType`, `types.GenericAlias`, `isinstance(x, int | str)`, and unmodified `Lib/typing.py` are supported. String/forward annotations and `tuple[T, ...]` remain open gaps (see `docs/GAPS.md`).

## Warnings

Canopy warns by default (`-Wannotation`) when a value contradicts an annotation—on annotated variables (`x: Optional[int] = "s"`), class fields, annotated parameters, or `-> T` returns. `int` and `bool` fit a `float` slot, `bool` fits an `int` slot, and any member of a union fits its union. Diagnostics go to stderr as `file:line:col: warning: message` with source context and caret:

```
prog.py:7:4: warning: Person.age is int (from parameter 'age: int' at line 2), but str is assigned here [-Wannotation]
p1.age = "22"
   ^
```

Annotations are hints at run time, as in `python3`. A mismatched value warns and widens only the affected slot or container (and its aliases) to a dynamically tagged `Value` so runtime behavior matches `python3` without raising a spurious `TypeError`. A `mypy --strict`-clean program has no mismatches and incurs no widening overhead. `-w` turns all warnings off, `-Werror` promotes warnings to errors (exit 1, no output written), and `-Wmixed` reports untyped variables, fields, or returns that widen to tagged values. See `docs/DESIGN.md` ("Warnings") for the full rules.
