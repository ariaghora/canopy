#!/usr/bin/env python3
"""Test harness for canopy, the Python-to-C compiler.  One command runs everything:

    python3 tests/run_tests.py            # needs ./canopy and runtime/rt.c
    python3 tests/run_tests.py --self-check   # no compiler needed: validates the test files

Standard library only.  Prints a diff for every failure, a pass/fail count per
group and in total, and exits 1 on any failure (2 when the setup is unusable,
e.g. the compiler binary is missing).

Groups
------
warnings   tests/warnings/*.py.  Warning programs: the harness compares the exact set of
           `file:line:col: warning: message` lines on canopy's stderr with the leading headers
           `# warning: <line>: <substring>` (repeatable; line exact, substring matched; missing or
           unexpected warnings fail), passing any `# flag: <arg>` lines to canopy, then compiles the
           C and compares stdout/exit code with python3. An `# expect-error: <substring>` header
           means `--emit-c` must exit 1, write no C file, and print an error line containing it.
           A `# warning-col: <line>: <col>` header additionally requires a warning at that column.
           One extra test runs the real driver with `-Werror` and requires no binary to be written.
dynamic    tests/dynamic/*.py.  Same as `run`, but the programs use dynamic features that
           cannot pass `mypy --strict`; mypy is not run on them. They may produce warnings: without
           `# warning:` headers their warnings are ignored; with headers they are checked exactly.
multi      tests/multi/<name>/main.py directories: each is a main file with sibling modules,
           compared with `python3 main.py` run in that directory. A leading `# expect-error: <substring>`
           makes it a compile-rejection test instead.
gap        tests/codon_gap/*.py (the 20 milestone-2 goal programs).  Same as `run`; warnings are
           ignored unless the program declares `# warning:` headers.
run        tests/run/*.py.  The harness runs `python3 file.py`, then
           `canopy file.py --emit-c x.c`, compiles x.c itself and runs the binary.
           stdout (bytes) and the exit code must be identical to CPython's.  The C
           compile is done by the harness, not by the canopy driver, so the warning
           flags are enforced whatever the driver does:
               cc -std=c11 -Wall -Wextra -Werror -O1 -Iruntime x.c rt.o -lm
           (rt.o is runtime/rt.c compiled once with the same flags).
           Strong invariant: every program here is `mypy --strict` clean and must produce zero
           default warnings; any warning line fails the test, and a `# warning:` header is rejected
           in this group. The same `# args:`, `# max-mem-mb:` and `# max-seconds:` headers apply.
           Programs that fail on purpose (ZeroDivisionError, failed assert, ...)
           are named err*.py: CPython exits 1 and so must the binary, with the
           same stdout produced before the failure.
           Arguments: a leading comment line `# args: a b 'c d'` (shlex syntax; the leading block of
           comment lines is scanned, any number of such lines) gives command-line arguments that are
           passed to BOTH `python3 file.py ...` and the binary, so `sys.argv` forms can be compared.
           Without the line the program runs with no arguments (the same holds for gap and dynamic).
           Caps: leading comment lines `# max-mem-mb: N` (memory, as measured below) and `# max-seconds: S` (wall time) set
           tighter limits for the BINARY of that program only (python3 keeps the default limits), so a test can
           prove that a loop stays linear in memory and time (tests/run/str_append_large.py).
reject     tests/reject/*.py.  First line `# expect-error: <substring>`.  Passes when
           `canopy file.py --emit-c x.c` exits 1 and some line of its output has the
           form `file:line:col: error: <message>` (file = this file, line within the
           file) whose message contains the substring.
runtime    tests/runtime_errors/*.py.  Programs whose behaviour intentionally
           DIFFERS from CPython, so they are never compared with python3.  Today:
           a few uncaught-exception and class-assignment programs.  (The 64-bit
           overflow programs that used to live here moved to tests/run/big_*.py
           when canopy got arbitrary-precision ints (F13): they are compared with
           python3 now.)  Header lines at the top of the file:
               # expect-exit: <code>            (default 0)
               # expect-stdout: <one line>      (repeat per line, in order)
               # expect-stderr: <substring>     (optional, repeatable)
           stdout must equal the listed lines exactly (none listed = empty).
smoke      two programs from tests/run built with the real driver
           (`canopy file.py -o out`), then run and compared with CPython; plus one build with the
           canopy executable copied alone into an empty directory with CANOPY_RUNTIME unset
           (the runtime is embedded in the executable).
lexer      tests/lexer_test.py: `canopy file --dump-tokens` against tokenize.
mypy       when mypy is available, `mypy --strict` on every file in tests/run and
           tests/runtime_errors; one test per file.  When it is not installed the
           group is reported as SKIPPED (not a failure unless --require-mypy).
           mypy is looked up as `mypy` on PATH, then `python3 -m mypy`, or use
           --mypy "CMD" / the MYPY environment variable.

portable   no compiler extension anywhere in the C: every runtime file (runtime/*.c, *.h, *.inc) and the C that canopy emits for every
           program of the groups above is scanned for the banned spellings (BANNED_C: builtin functions, the 128-bit integer type, attributes,
           typeof, asm, __extension__, __has_*, __GNUC__ / __clang__ tests, statement expressions, case ranges, `?:`, binary literals). A
           `-pedantic` compile is not enough (it exits 0 with all of these present), so the scan is separate; one case checks that the scan itself
           catches every spelling. tests/edge_check.py (the 64-bit edge arithmetic against python3's big integers) runs here too. The C
           compiler flags of every group include -pedantic-errors. tests/portable_cc.py builds the emitted C with GCC 14 and with TinyCC
           (no GNU extensions) in Docker; it needs Docker, so it is not a group.
limits     tests/limits.py self-check: each of the child-process limits below really fires.

Every child process (CPython, canopy, cc, the test binaries, mypy) runs through
tests/limits.py in its own process group with three limits: wall time (--timeout,
default 30 s), memory of the whole group (macOS: physical footprint, which counts compressed and swapped pages;
Linux: resident plus swap; --max-mem-mb, default 2048) and
captured output per stream (--max-out-mb, default 16).  When one is reached the whole
group is killed and the test fails with its own label in the report: [TIMEOUT],
[MEMORY LIMIT] or [OUTPUT LIMIT]; the summary counts them.

Options: --canopy PATH (or CANOPY env; default ./canopy at the repository root),
--cc PATH (default cc), --runtime DIR (default runtime), -k SUBSTR (only tests
whose name contains it, repeatable), --only GROUP (repeatable), -j N, -v,
--keep DIR (keep the generated C and binaries there), --timeout SECONDS.
"""
from __future__ import annotations

import argparse
import atexit
import concurrent.futures
import contextlib
import difflib
import functools
import importlib.machinery
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import warnings as py_warnings
from pathlib import Path
from typing import Callable, Iterator, NamedTuple, TypeVar, cast

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
import lexer_test  # noqa: E402
import limits  # noqa: E402
import harness_cache as hc  # noqa: E402

CFLAGS_BASE = ["-std=c11", "-pedantic-errors", "-Wall", "-Wextra", "-Werror"]
CFLAGS = [*CFLAGS_BASE, "-O2"]
GROUPS = ("run", "multi", "warnings", "dynamic", "gap", "reject", "runtime", "smoke", "lexer", "mypy", "limits", "portable")
LIMITS = {"rss": limits.DEFAULT_RSS, "out": limits.DEFAULT_OUT}  # set from the command line in main()
SMOKE_PREFERRED = ("prog_fib.py", "arith_basic.py")
MIN_RUN, MIN_REJECT = 60, 25
ERROR_LINE = re.compile(r"^(?P<file>.+?):(?P<line>\d+):(?P<col>\d+): error: (?P<msg>.*)$", re.M)
ARGS_LINE = re.compile(r"^#\s*args:(?P<args>.*)$")
LIMIT_LINE = re.compile(r"^#\s*(?P<key>max-mem-mb|max-seconds):\s*(?P<val>\d+(?:\.\d+)?)\s*$")
EXPECT_ERROR = re.compile(r"^#\s*expect-error:\s*(?P<sub>.*?)\s*$")
WARN_LINE = re.compile(r"^(?P<file>.+?):(?P<line>\d+):(?P<col>\d+): warning: (?P<msg>.*)$", re.M)
WARN_HEADER = re.compile(r"^#\s*warning:\s*(?P<line>\d+):\s*(?P<text>.*?)\s*$")
WARN_COL_HEADER = re.compile(r"^#\s*warning-col:\s*(?P<line>\d+):\s*(?P<col>\d+)\s*$")
FLAG_HEADER = re.compile(r"^#\s*flags?:\s*(?P<args>.*?)\s*$")

# Spellings that mark a compiler extension. The runtime and every C file canopy emits must contain none of them (docs/DESIGN.md, "Portable C").
# String and character literals are blanked first (a Python name such as "__builtins__" is data, not C).
BANNED_C = re.compile(
    r"(?<![A-Za-z0-9_])(?:__builtin\w*|__int128\w*|__attribute\w*|__typeof\w*|typeof|__asm\w*|asm|__extension__|__has_\w+|__GNUC\w*|__clang\w*"
    r"|__COUNTER__|__auto_type|__label__|__thread|__restrict\w*|__inline\w*|__volatile\w*|__alignof__|__signed__|__const__)(?![A-Za-z0-9_])"
    r"|\(\s*\{|\bcase\s+[^:;\n]*\.\.\.|\?\s*:|(?<![\w.])0[bB][01]+\b"
)
C_LITERAL = re.compile(r'"(?:\\.|[^"\\\n])*"|\'(?:\\[0-9A-Za-z]+|\\.|[^\'\\\n])\'')

# Reject cases that are not valid Python modules, so they cannot be checked in as .py
# files (the repository compiles every .py file).  The harness writes them out.
INLINE_REJECT: dict[str, str] = {
    "syntax_unterminated_string": '# expect-error: unterminated string\nx = "abc\nprint(x)\n',
    "syntax_bad_dedent": "# expect-error: unindent does not match\nif True:\n        x = 1\n    y = 2\n",
    "syntax_unexpected_indent": "# expect-error: unexpected indent\nx = 1\n    y = 2\n",
    "syntax_missing_block": "# expect-error: expected an indented block\nif True:\nx = 1\n",
    "syntax_unclosed_paren": "# expect-error: '('\nx = (1 + 2\nprint(x)\n",
    "syntax_invalid_token": "# expect-error: invalid\nx = 1 $ 2\n",
    "syntax_return_outside_function": "# expect-error: outside function\nreturn 1\n",
    "syntax_break_outside_loop": "# expect-error: outside loop\nbreak\n",
    "syntax_continue_outside_loop": "# expect-error: outside loop\ncontinue\n",
    "syntax_bytes_mixed_literal": "# expect-error: cannot mix bytes and nonbytes literals\nx = b'a' 'b'\nprint(x)\n",
    "syntax_bytes_non_ascii": "# expect-error: bytes can only contain ASCII literal characters\nx = b'é'\nprint(x)\n",
    "syntax_unicode_escape_out_of_range": "# expect-error: escape\nx = '\\U00110000'\nprint(x)\n",
    "syntax_unicode_escape_truncated": "# expect-error: escape\nx = '\\u12'\nprint(x)\n",
    "syntax_hex_escape_truncated": "# expect-error: escape\nx = '\\x4'\nprint(x)\n",
}


def write_inline_reject(directory: Path) -> list[Path]:
    directory.mkdir(parents=True, exist_ok=True)
    paths = []
    for name, src in INLINE_REJECT.items():
        p = directory / f"{name}.py"
        p.write_text(src, encoding="utf-8")
        paths.append(p)
    return paths


# Chain tests.  The parser accepts at most P_MAX_NESTING (8000, src/parser.odin) levels of nesting in one
# expression, and a chain such as `x + x + ... + x` costs one level per operator.  Programs of that size are too
# long to check in, so the harness writes them out (like INLINE_REJECT).  The C compilers must cope with every chain
# form at that depth, which is why the emitter writes comparison, conditional, `not`, `and` and `or` chains flat
# (clang stops at 2048 nested brackets).  Every chain sits in a function of its own: clang takes minutes over one
# function that holds a dozen 8000-term chains.
CHAIN_EDGE = 7997  # operators in the longest accepted `print(x + x + ... + x)`
CHAIN_NEAR = 7990  # a few below the edge; the other chain forms cost the same or less per operator
METHOD_NEAR = 3990  # `.upper()` is two trailers, so the longest method chain is 3998 calls
CHAIN_OVER = 8000  # one level more than any form allows: a compile error


def _chain(first: str, op: str, n: int, last: str = "") -> str:
    return first + op * n + last


def _chain_fn(exprs: list[str]) -> str:
    """One typed function per expression, each printing it; x = 1, y = 1.0, s = 'a', b = True, v = vs[0] = 1 (a tagged value)."""
    out = 'vs = [1, "a"]\n\n\n'
    for i, e in enumerate(exprs):
        out += f"def f{i}(x: int, y: float, s: str, b: bool) -> None:\n    v = vs[0]\n    print({e})\n\n\n"
    return out + "".join(f'f{i}(1, 1.0, "a", True)\n' for i in range(len(exprs)))


def chain_run_programs() -> dict[str, str]:
    """Chains that CPython parses too: the binary's output must equal python3's."""
    n, m = CHAIN_NEAR, METHOD_NEAR
    c = _chain
    alt = "b" + "".join(" and b" if i % 2 == 0 else " or b" for i in range(n))
    cmp_mixed = "x" + "".join(" <= y" if i % 2 == 0 else " <= x" for i in range(n))
    mod_head = 'vs = [1, "a"]\nx = 1\ny = 1.0\ns = "a"\nb = True\nv = vs[0]\n'
    mod_exprs = [c("x", " + x", n), c("y", " * y", n), c("s", " + s", n), c("x", " <= x", n), c("b", " and b", n),
                 c("v", " + v", n), c("s", ".upper()", m), c("x", " | x", n)]
    return {
        "chain_arith": _chain_fn([c("x", " + x", n), c("x", " - x", n), c("x", " * x", n), c("x", " // x", n),
                                  c("x", " % x", n), c("x", " / x", n), c("y", " + y", n), c("y", " * y", n),
                                  c("y", " - y", n), c("s", " + s", n), c("s", " * 1", n), c("y", " + x", n)]),
        "chain_bits": _chain_fn([c("x", " | x", n), c("x", " & x", n), c("x", " ^ x", n), c("x", " << 0", n),
                                 c("x", " >> 0", n)]),
        "chain_logic": _chain_fn([c("b", " and b", n), c("b", " or b", n), c("x", " and x", n),
                                  c("(x - 1)", " or (x - 1)", n, " or x"), alt, c("not b or ", "not b or ", n - 1, "b"),
                                  c("v", " and v", n), c("v", " or v", n)]),
        "chain_compare": _chain_fn([c("x", " <= x", n), c("x", " < x", n), c("x", " == x", n), c("s", " == s", n),
                                    cmp_mixed, c("v", " <= v", n), c("v", " < v", n)]),
        "chain_value": _chain_fn([c("v", " + v", n), c("v", " * v", n), c("v", " - v", n), c("v", " | v", n)]),
        "chain_trailers": _chain_fn([c("s", ".upper()", m), c("s", "[0]", n), c("s", "[0:1]", n)]),
        "chain_ternary": _chain_fn([c("x if b else ", "x if b else ", 2099, "x"),
                                    c("x if not b else ", "x if not b else ", 2099, "y"),
                                    c("y if x > 5 > 4 else ", "y if x > 5 > 4 else ", 2099, "x")]),
        "chain_module_level": mod_head + "".join(f"print({e})\n" for e in mod_exprs),
        "chain_edge": "x = 1\nprint(" + c("x", " + x", CHAIN_EDGE) + ")\n",
        "chain_edge_return": "def f(x: int) -> int:\n    return " + c("x", " + x", CHAIN_EDGE) + "\n\n\nprint(f(1))\n",
    }


def chain_runtime_programs() -> dict[str, str]:
    """Chains that CPython's own parser refuses (it recurses once per unary operator and per conditional) but that
    canopy accepts up to the limit; the expected output is worked out by hand."""
    n, odd = CHAIN_NEAR, CHAIN_NEAR - 1  # n is even
    mix = "".join("x if b else " if i % 2 == 0 else "y if b else " for i in range(n))
    cases = [
        ("- " * n + "x", "1"), ("- " * odd + "x", "-1"), ("~ " * n + "x", "1"), ("~ " * odd + "x", "-2"),
        ("+ " * n + "x", "1"), ("not " * n + "b", "True"), ("not " * odd + "b", "False"),
        ("x if b else " * n + "x", "1"), ("x if not b else " * n + "y", "1.0"), (mix + "x", "1"),
        ("y if x > 5 > 4 else " * n + "x", "1"), ("- " * n + "v", "1"), ("- " * odd + "v", "-1"),
        ("not " * n + "v", "True"), ("v if not b else " * n + "vs[1]", "a"),
    ]
    head = "".join(f"# expect-stdout: {out}\n" for _, out in cases)
    return {"chain_unary_ternary": head + _chain_fn([e for e, _ in cases])}


def chain_reject_programs() -> dict[str, str]:
    """One level above the limit: a clear compile error, not a crash of canopy or of the C compiler."""
    c = _chain
    pre = '# expect-error: nested too deeply\nvs = [1, "a"]\nx = 1\ny = 1.0\ns = "a"\nb = True\nv = vs[0]\n'
    cases = {
        "add_edge_plus_one": c("x", " + x", CHAIN_EDGE + 1), "add": c("x", " + x", CHAIN_OVER),
        "mul_float": c("y", " * y", CHAIN_OVER), "concat": c("s", " + s", CHAIN_OVER),
        "bit_or": c("x", " | x", CHAIN_OVER), "and": c("b", " and b", CHAIN_OVER),
        "or_value": c("v", " or v", CHAIN_OVER), "not": "not " * CHAIN_OVER + "b",
        "neg": "- " * CHAIN_OVER + "x", "ternary": "x if b else " * CHAIN_OVER + "x",
        "subscript": c("s", "[0]", CHAIN_OVER), "method": c("s", ".upper()", METHOD_NEAR + 10),
        "sub_value": c("v", " - v", CHAIN_OVER),
    }
    return {f"nest_over_{name}": f"{pre}print({expr})\n" for name, expr in cases.items()}


INLINE_REJECT.update(chain_reject_programs())


def write_inline_chains(directory: Path) -> tuple[list[Path], list[Path]]:
    """Write the chain programs; returns (programs compared with python3, programs with an expected output)."""
    directory.mkdir(parents=True, exist_ok=True)
    written: list[list[Path]] = []
    for programs in (chain_run_programs(), chain_runtime_programs()):
        paths = []
        for name, src in programs.items():
            p = directory / f"{name}.py"
            p.write_text(src, encoding="utf-8")
            paths.append(p)
        written.append(paths)
    return written[0], written[1]


class Result(NamedTuple):
    group: str
    name: str
    status: str  # pass | fail | skip
    detail: str = ""


class Proc(NamedTuple):
    rc: int | None  # None: a limit was reached (see `limit`); negative: killed by a signal; -1000: could not start
    out: bytes
    err: bytes
    limit: str = ""  # "" or one of limits.LABELS


class Ctx:
    def __init__(self, args: argparse.Namespace, work: Path, *, stop_event: threading.Event | None = None) -> None:
        self.args = args
        self.canopy = Path(args.canopy).resolve()
        self.cc: str = args.cc
        self.python: str = args.python
        self.runtime = (ROOT / args.runtime).resolve()
        self.timeout: float = args.timeout
        self.work = work
        self.rt_obj = work / "libcanopy_rt.a"
        opt = getattr(args, "opt", "O2")
        self.cflags: list[str] = [*CFLAGS_BASE, f"-{opt}"]
        self.no_cache: bool = bool(getattr(args, "no_cache", False))
        cache_dir_arg = getattr(args, "cache_dir", None)
        self.cache_root: Path | None = (
            None
            if self.no_cache
            else (Path(cache_dir_arg).expanduser().resolve() if cache_dir_arg else hc.default_cache_root())
        )
        self.py_fp: str = hc.python_fingerprint(self.python) if self.cache_root is not None else ""
        self.ext_flags: dict[str, tuple[list[str], list[str]]] = hc.resolve_all_ext_flags()
        self.split_bytes: int = max(0, int(getattr(args, "split_kb", 1024))) * 1024
        jobs = max(1, int(getattr(args, "jobs", os.cpu_count() or 4)))
        self._jobs: int = jobs
        # Cap concurrent heavy inline-chain monolithic compiles to avoid saturating P-cores/RAM.
        self.chain_sem = threading.Semaphore(max(1, min(4, jobs // 2)) if jobs >= 2 else 1)
        self.split_key: str | None = None
        self.split_cache_dir: Path = work / "split_cache"
        self.strict_cc: Path | None = None
        self.split_gate: hc.SplitGate | None = None
        self._split_init_lock = threading.Lock()
        self.keep = bool(getattr(args, "keep", None))
        self.stop_event = stop_event if stop_event is not None else threading.Event()

    def ensure_split_env(self) -> tuple[Path, Path, hc.SplitGate]:
        """Lazily initialize the persistent (or ephemeral) split-TU cache directory and strict CC wrapper."""
        if self.strict_cc is not None and self.split_gate is not None:
            return self.split_cache_dir, self.strict_cc, self.split_gate
        with self._split_init_lock:
            if self.strict_cc is not None and self.split_gate is not None:
                return self.split_cache_dir, self.strict_cc, self.split_gate
            if self.cache_root is not None:
                self.split_key = hc.split_cache_key(self.canopy, self.runtime, self.cc, self.cflags)
                self.split_cache_dir = self.cache_root / "split" / self.split_key
            else:
                self.split_cache_dir = self.work / "split_cache"
            self.strict_cc = hc.ensure_strict_cc_wrapper(self.split_cache_dir, self.cc, self.cflags)
            self.split_gate = hc.SplitGate(self.split_cache_dir, self._jobs)
            return self.split_cache_dir, self.strict_cc, self.split_gate


@contextlib.contextmanager
def managed_work_dir(work: Path, *, keep: bool = False, stop_event: threading.Event | None = None) -> Iterator[Path]:
    """Ensure `work` is removed on normal exit, exception, atexit, or SIGTERM/SIGINT/SIGHUP (unless `keep` is True)."""
    cleaned = False
    sig_code: int | None = None

    def cleanup() -> None:
        nonlocal cleaned
        if keep or cleaned:
            return
        cleaned = True
        for _ in range(3):
            if not work.exists():
                break
            shutil.rmtree(work, ignore_errors=True)
            if work.exists():
                time.sleep(0.05)

    prev_handlers: dict[int, object] = {}
    in_main_thread = threading.current_thread() is threading.main_thread()

    def _on_signal(signum: int, _frame: object) -> None:
        nonlocal sig_code
        if stop_event is not None:
            stop_event.set()
        if sig_code is not None:
            cleanup()
            os._exit(128 + signum)
        sig_code = 128 + signum
        if signum == signal.SIGINT:
            raise KeyboardInterrupt
        raise SystemExit(sig_code)

    if not keep:
        atexit.register(cleanup)
    if in_main_thread:
        for sig_name in ("SIGTERM", "SIGINT", "SIGHUP"):
            sig = getattr(signal, sig_name, None)
            if sig is not None:
                prev_handlers[sig] = signal.getsignal(sig)
                signal.signal(sig, _on_signal)
    try:
        yield work
    finally:
        cleanup()
        if not keep:
            atexit.unregister(cleanup)
        if in_main_thread:
            for sig, prev in prev_handlers.items():
                signal.signal(sig, prev)  # type: ignore[arg-type]
        if sig_code is not None and any(
            t is not threading.main_thread() and t.is_alive() for t in threading.enumerate()
        ):
            sys.stdout.flush()
            sys.stderr.flush()
            os._exit(sig_code)


def sh(argv: list[str], timeout: float, cwd: Path | None = None, max_rss: int | None = None) -> Proc:
    """Run a child under the time, memory and output limits (tests/limits.py)."""
    r = limits.run_limited(argv, timeout, cwd=cwd, max_rss=max_rss or LIMITS["rss"], max_out=LIMITS["out"])
    return Proc(r.rc, r.out, r.err, r.limit)


def text(b: bytes) -> str:
    return b.decode("utf-8", "backslashreplace")


def tail(b: bytes, n: int = 8) -> str:
    lines = text(b).rstrip().split("\n")
    return "\n".join(lines[-n:])


def describe_rc(p: Proc) -> str:
    if p.limit:
        return f"[{p.limit}] reached, the child process group was killed"
    if p.rc is None:
        return "no exit code"
    if p.rc < 0:
        return f"killed by signal {-p.rc}" if p.rc > -1000 else "could not start"
    return f"exit {p.rc}"


def read_args(path: Path) -> list[str]:
    """The `# args: ...` lines of the leading comment block of a test program (shlex syntax), else []."""
    found: list[str] = []
    with path.open(encoding="utf-8") as f:
        for line in f:
            if not line.startswith("#"):
                break
            m = ARGS_LINE.match(line.rstrip("\r\n"))
            if m:
                found += shlex.split(m.group("args"))
    return found


def read_run_limits(path: Path) -> tuple[int | None, float | None]:
    """(max memory MB, max seconds) of the binary from the `# max-mem-mb: N` / `# max-seconds: S` lines of the leading
    comment block of a test program; None for a cap the file does not set (the harness default applies)."""
    mem: int | None = None
    seconds: float | None = None
    with path.open(encoding="utf-8") as f:
        for line in f:
            if not line.startswith("#"):
                break
            m = LIMIT_LINE.match(line.rstrip("\r\n"))
            if m and m.group("key") == "max-mem-mb":
                mem = int(float(m.group("val")))
            elif m:
                seconds = float(m.group("val"))
    return mem, seconds


def run_cpython(
    ctx: Ctx,
    path: Path,
    wd: Path,
    args: list[str] | None = None,
    *,
    is_multi: bool = False,
    timeout: float | None = None,
) -> Proc:
    # PYTHONHASHSEED=0: canopy's str hash is CPython's siphash13 with a zero key, so a set of strings iterates in
    # the same order only when python3 runs with the hash seed 0 (ints, floats, bools, None and tuples of them
    # hash the same under any seed). `-I` would ignore the variable, so it is never used for this oracle run.
    argv_args = args or []
    oracle_key = ""
    if ctx.cache_root is not None and ctx.py_fp and hc.is_oracle_cacheable(path, is_multi=is_multi):
        oracle_key = hc.oracle_cache_key(ctx.py_fp, path, argv_args, is_multi=is_multi)
        cached = hc.oracle_get(ctx.cache_root, oracle_key)
        if cached is not None:
            return Proc(cached[0], cached[1], cached[2])
    env_py = ["env", "PYTHONHASHSEED=0", ctx.python, "-X", "utf8", "-B", str(path), *argv_args]
    res = sh(env_py, ctx.timeout if timeout is None else timeout, cwd=wd)
    if oracle_key and res.rc is not None and res.rc >= 0 and not res.limit:
        hc.oracle_put(ctx.cache_root, oracle_key, res.rc, res.out, res.err, path=path)
    return res


def diff_outputs(exp: bytes, got: bytes, limit: int = 40) -> str:
    a = text(exp).splitlines(keepends=True)
    b = text(got).splitlines(keepends=True)
    d = [ln.rstrip("\n") for ln in difflib.unified_diff(a, b, "python3 stdout", "binary stdout", n=2)]
    if not d and exp != got:
        d = ["(the outputs differ only in bytes that do not show up in lines, e.g. a missing final newline)"]
    if len(d) > limit:
        d = d[:limit] + [f"... {len(d) - limit} more diff lines"]
    return "\n".join(d)

TRACEBACK_HEAD = b"Traceback (most recent call last)"

# The one legitimate difference: `RecursionError: Stack overflow (used N kB) while ...` of a walk over containers nested
# beyond the C stack. N is the C stack in use at that moment, which depends on the machine and on the build, so only the
# number is replaced; the class and the text around it must still be equal.
STACK_USED = re.compile(r"^(RecursionError: Stack overflow )\(used \d+ kB\)")


def final_error_line(err: bytes, need_traceback: bool) -> str:
    """The `Type: message` line that ends the report of an uncaught exception on stderr. With need_traceback the
    stderr must hold a CPython traceback ('' otherwise); without it the last non-empty line is returned as it is."""
    if need_traceback and TRACEBACK_HEAD not in err:
        return ""
    lines = [ln for ln in text(err).splitlines() if ln.strip()]
    return STACK_USED.sub(r"\1(used N kB)", lines[-1]) if lines else ""

def stderr_problem(exp_rc: int | None, exp_err: bytes, got_err: bytes) -> str:
    """'' unless python3 died with an uncaught exception and the binary's last stderr line is not python3's."""
    want = final_error_line(exp_err, True) if exp_rc else ""
    if not want:
        return ""
    have = final_error_line(got_err, False)
    if have == want:
        return ""
    return f"uncaught exception text differs:\n  python3: {want}\n  binary:  {have}"


def compare_runs(exp: Proc, got: Proc) -> str:
    """'' when the binary behaved like CPython, else a report with a diff."""
    problems = [f"{who}: {describe_rc(pr)}" for who, pr in (("python3", exp), ("the binary", got)) if pr.limit]
    if problems:
        return "\n".join(problems)
    if got.rc != exp.rc:
        problems.append(f"exit code: python3 gave {describe_rc(exp)}, the binary gave {describe_rc(got)}")
    if got.out != exp.out:
        problems.append("stdout differs:\n" + diff_outputs(exp.out, got.out))
    stderr_report = stderr_problem(exp.rc, exp.err, got.err)
    if stderr_report:
        problems.append(stderr_report)
    if problems:
        if got.err.strip():
            problems.append("binary stderr (last lines):\n" + tail(got.err))
        return "\n".join(problems)
    return ""


def build_rt(ctx: Ctx) -> str:
    """Validate runtime/rt.c (base + EXT_UNITS) and compile every runtime/rt_*.c strictly into libcanopy_rt.a."""
    archive, err, _hit = hc.build_strict_rt_archive(
        cc=ctx.cc,
        cflags=ctx.cflags,
        runtime_dir=ctx.runtime,
        work_dir=ctx.work,
        jobs=max(1, int(getattr(ctx.args, "jobs", os.cpu_count() or 4))),
        timeout=max(120.0, ctx.timeout * 4),
        max_rss=LIMITS["rss"],
        max_out=LIMITS["out"],
        cache_root=ctx.cache_root,
        keep_objs=ctx.keep,
        stop_event=ctx.stop_event,
        ext_flags=ctx.ext_flags,
    )
    if err or archive is None:
        return err or "failed to build runtime archive"
    ctx.rt_obj = archive
    return ""


EXT_UNITS = hc.EXT_UNITS


def ext_link_args(ctx: Ctx, c_text: str) -> tuple[list[str], list[str], str]:
    """Return linker flags for optional external native units referenced by `c_text` (already archived in libcanopy_rt.a)."""
    extra_libs: list[str] = []
    for stem, (marker, _macro, _pkg, _fb, _hb) in EXT_UNITS.items():
        if marker not in c_text:
            continue
        _cflags, libs = ctx.ext_flags[stem]
        for lib in libs:
            if lib not in extra_libs:
                extra_libs.append(lib)
    return [], extra_libs, ""


def compile_with_canopy(ctx: Ctx, path: Path, wd: Path, flags: list[str] | None = None) -> tuple[Path | None, str, list[tuple[int, str]]]:
    """canopy --emit-c (with optional warning flags), then the harness's own cc call.
    Returns (exe, error, warnings); warnings is [(line, message)] from this source file."""
    csrc = wd / "out.c"
    exe = wd / "out.bin"
    p = sh([str(ctx.canopy), str(path), "--emit-c", str(csrc), *(flags or [])], ctx.timeout)
    if p.rc != 0:
        return None, (f"canopy --emit-c failed ({describe_rc(p)}); it must accept this program:\n"
                      f"{text(p.err + p.out).strip()}"), []
    if not csrc.is_file():
        return None, "canopy exited 0 but wrote no C file", []
    c_text = csrc.read_text(encoding="utf-8", errors="replace")
    banned = banned_in_c(c_text)
    if banned:
        return None, "the generated C contains a compiler extension:\n" + "\n".join(f"  line {n}: {s}" for n, s in banned[:10]), []
    warnings = parse_warnings(p, path)
    ext_objs, ext_libs, ext_err = ext_link_args(ctx, c_text)
    if ext_err:
        return None, ext_err, []
    if ctx.stop_event.is_set():
        return None, "interrupted", []
    is_inline_chain = path.parent.name == "inline_chains"
    # Synthetic 7990-term expression chain stress tests compile at strict -O0 monolithic: Apple clang
    # spends ~172s at -O2 (~24s at -O1, ~1.7s at -O0) optimizing 7990-term jump-threading chains while
    # every checked-in test compiles at strict -O2 (ctx.cflags). Strict -std=c11 -pedantic-errors -Wall
    # -Wextra -Werror, the 2048-bracket limit, banned_in_c, strict -O2 libcanopy_rt.a linking, and
    # differential execution against CPython remain 100% enforced.
    if (not is_inline_chain) and csrc.stat().st_size >= ctx.split_bytes:
        if not ctx.keep:
            csrc.unlink(missing_ok=True)
        split_exe, split_err = split_build(ctx, path, wd, flags)
        if split_exe is None:
            return None, split_err, []
        return split_exe, "", warnings
    compile_flags = [*CFLAGS_BASE, "-O0"] if is_inline_chain else ctx.cflags
    cc_cmd = [ctx.cc, *compile_flags, f"-I{ctx.runtime}", str(csrc), str(ctx.rt_obj), *ext_objs, "-lm", *ext_libs, "-o", str(exe)]
    if is_inline_chain:
        with ctx.chain_sem:
            cc = sh(cc_cmd, 240)
    else:
        cc = sh(cc_cmd, 120)
    if cc.rc != 0:
        return None, (f"generated C failed to compile with {' '.join(compile_flags)} ({describe_rc(cc)}):\n"
                      f"{tail(cc.err, 25)}"), []
    if os.environ.get("CANOPY_TEST_SPLIT"):
        split_exe, split_err = split_build(ctx, path, wd, flags)
        if split_exe is None:
            return None, split_err, []
        return split_exe, "", warnings
    return exe, "", warnings

def split_build(ctx: Ctx, path: Path, wd: Path, flags: list[str] | None) -> tuple[Path | None, str]:
    """Build the program with the real driver (`canopy file.py -o exe`) in strict-C11 split-TU mode.

    Uses the bounded, race-free persistent (or per-run under --no-cache) split cache, a stable-path
    strict_cc.sh wrapper enforcing ctx.cflags, and tests/limits.py resource limits.
    """
    split_dir, wrapper, gate = ctx.ensure_split_env()
    exe = wd / "out.split.bin"
    cmd = [
        "env",
        "CANOPY_SPLIT_STRICT=1",
        f"CANOPY_CACHE_DIR={split_dir}",
        f"CANOPY_RUNTIME={ctx.runtime}",
        f"CANOPY_THREADS={gate.threads_per_build}",
        str(ctx.canopy),
        str(path),
        "-o",
        str(exe),
        "--cc",
        str(wrapper),
        *(flags or []),
    ]
    rss = max(LIMITS["rss"], 4096 << 20)
    with gate, hc.shared_split_lock(ctx.cache_root):
        p = sh(cmd, max(300.0, ctx.timeout * 2), max_rss=rss)
    if p.rc != 0 or not exe.is_file():
        return None, f"split build (canopy -o) failed ({describe_rc(p)}):\n{text(p.err + p.out)[-3000:]}"
    return exe, ""


_ACTIVE_WDS = threading.local()
_TestFn = TypeVar("_TestFn", bound=Callable[..., Result])


def workdir(ctx: Ctx, group: str, name: str) -> Path:
    wd = ctx.work / group / re.sub(r"[^A-Za-z0-9_.-]", "_", name)
    wd.mkdir(parents=True, exist_ok=True)
    stack: list[list[Path]] | None = getattr(_ACTIVE_WDS, "stack", None)
    if stack:
        stack[-1].append(wd)
    return wd


def clean_test_workdir(fn: _TestFn) -> _TestFn:
    """Run a test helper and immediately remove every `workdir()` it created in `finally:` unless `--keep` is set."""
    @functools.wraps(fn)
    def wrapper(ctx: Ctx, *args: object, **kwargs: object) -> Result:
        stack: list[list[Path]] | None = getattr(_ACTIVE_WDS, "stack", None)
        if stack is None:
            stack = []
            _ACTIVE_WDS.stack = stack
        created: list[Path] = []
        stack.append(created)
        try:
            return fn(ctx, *args, **kwargs)
        finally:
            stack.pop()
            if not ctx.keep:
                for wd in created:
                    shutil.rmtree(wd, ignore_errors=True)
    return cast(_TestFn, wrapper)


@contextlib.contextmanager
def test_workdir(ctx: Ctx, group: str, name: str) -> Iterator[Path]:
    """Create a per-test working directory and delete it on exit unless --keep is set."""
    wd = workdir(ctx, group, name)
    try:
        yield wd
    finally:
        if not ctx.keep:
            shutil.rmtree(wd, ignore_errors=True)


# ---------------------------------------------------------------- run / smoke

def test_run(ctx: Ctx, path: Path, group: str = "run") -> Result:
    name = f"{group}/{path.name}"
    with test_workdir(ctx, group, path.name) as wd:
        args = read_args(path)
        hdrs = read_run_headers(path)
        max_mb, max_seconds = read_run_limits(path)
        oracle_timeout = max(ctx.timeout, 60.0) if (max_seconds and ctx.timeout >= 30.0) else ctx.timeout
        exp = run_cpython(ctx, path, wd, args, timeout=oracle_timeout)
        if exp.rc is None or exp.rc < 0:
            return Result(group, name, "fail", f"the test program itself is broken: python3 {describe_rc(exp)}")
        if ctx.stop_event.is_set():
            return Result(group, name, "skip", "interrupted")
        exe, err, warnings = compile_with_canopy(ctx, path, wd, hdrs.flags)
        if exe is None:
            return Result(group, name, "fail", err)
        warn_problems: list[str] = []
        if group == "run":
            if hdrs.warnings:
                warn_problems.append("tests/run programs must not expect warnings (the invariant is that every "
                                     "program in tests/run is mypy --strict clean and warns in no default mode)")
            if warnings:
                warn_problems.append("unexpected warning(s) in a tests/run program:\n  " +
                                     "\n  ".join(f"{ln}:{col}: {msg}" for ln, col, msg in warnings))
        elif hdrs.warnings:
            warn_problems += compare_warnings(hdrs.warnings, warnings)
        # tests/dynamic and tests/codon_gap may warn: without `# warning:` headers their warnings are ignored.
        if warn_problems:
            return Result(group, name, "fail", "\n".join(warn_problems))
        if ctx.stop_event.is_set():
            return Result(group, name, "skip", "interrupted")
        got = sh([str(exe), *args], max_seconds or ctx.timeout, cwd=wd, max_rss=(max_mb << 20) if max_mb else None)
        report = compare_runs(exp, got)
        return Result(group, name, "fail" if report else "pass", report)


_BANNED_LIT_TOKENS = (
    "__builtin", "__int128", "__attribute", "__typeof", "__asm", "__extension__",
    "__has_", "__GNUC", "__clang", "__COUNTER__", "__auto_type", "__label__",
    "__thread", "__restrict", "__inline", "__volatile", "__alignof__", "__signed__",
    "__const__", "typeof", "asm", "...", "0b", "0B",
)
_BANNED_SPACE_TOK = re.compile(r"\(\s*\{|\?\s*:")


def banned_in_c(src: str) -> list[tuple[int, str]]:
    """(line number, spelling) of every banned spelling in the C text `src`, comments included."""
    hit_lines: set[int] = set()
    for tok in _BANNED_LIT_TOKENS:
        idx = src.find(tok)
        while idx != -1:
            ls = src.rfind("\n", 0, idx) + 1
            hit_lines.add(ls)
            le = src.find("\n", idx)
            if le == -1:
                break
            idx = src.find(tok, le + 1)
    for m in _BANNED_SPACE_TOK.finditer(src):
        hit_lines.add(src.rfind("\n", 0, m.start()) + 1)
    if not hit_lines:
        return []
    found: list[tuple[int, str]] = []
    ln = 1
    prev = 0
    for ls in sorted(hit_lines):
        ln += src.count("\n", prev, ls)
        prev = ls
        le = src.find("\n", ls)
        line = src[ls:] if le == -1 else src[ls:le]
        m = BANNED_C.search(C_LITERAL.sub('""', line))
        if m:
            found.append((ln, m.group(0)))
    return found


def test_portable_file(path: Path) -> Result:
    found = banned_in_c(path.read_text(encoding="utf-8"))
    name = f"portable/{path.name}"
    if found:
        return Result("portable", name, "fail", "compiler extension(s) in the runtime:\n" + "\n".join(f"  line {n}: {s}" for n, s in found[:20]))
    return Result("portable", name, "pass")


PORTABLE_BAD = [
    "if (__builtin_add_overflow(a, b, &r)) f();", "unsigned __int128 x = 1;", "static __attribute__((unused)) int f(void);",
    "__typeof__(x) y;", "typeof(x) y;", "__asm__(\"nop\");", "asm volatile(\"nop\");", "__extension__ typedef int t;", "#if __has_warning(\"-Wx\")",
    "#ifdef __GNUC__", "#if defined(__clang__)", "int v = ({ 1; });", "case 1 ... 3: break;", "x = a ?: b;", "int b = 0b101;", "__auto_type z = 1;",
    "uintptr_t t = (uintptr_t)__builtin_frame_address(0);", "static __inline__ int f(void);",
]
PORTABLE_GOOD = [
    'const char *s = "__builtins__ __int128 __attribute__ ({ ?:";', "rt_int py___builtin_x = a ? b : c;", "/* CPython's __doc__ */", "int x = 0xB1;",
    "double d = 1e3; char c = '\\'';", "typeof_x = 1; asm_y = 2;", "switch (x) { case 1: break; }", "int a = (1) ? 2 : 3;",
]


def test_portable_selftest() -> Result:
    """The scan must catch every banned spelling and pass ordinary C: a check that finds nothing proves nothing."""
    problems = [f"not caught: {s}" for s in PORTABLE_BAD if not banned_in_c(s)]
    problems += [f"false alarm: {s}" for s in PORTABLE_GOOD if banned_in_c(s)]
    return Result("portable", "portable/checker-self-test", "fail" if problems else "pass", "\n".join(problems))


def test_edge_check(ctx: Ctx) -> Result:
    p = sh([ctx.python, "-I", str(HERE / "edge_check.py"), "--cc", ctx.cc], 300)
    out = text(p.out + p.err).strip()
    name = "portable/edge-differential (tests/edge_check.py)"
    if p.rc != 0:
        return Result("portable", name, "fail", f"{describe_rc(p)}:\n{tail((p.out + p.err), 30)}")
    return Result("portable", name, "pass", out.split("\n")[0])


class RunHeaders(NamedTuple):
    warnings: list[tuple[int, str]]
    warning_cols: list[tuple[int, int]]
    flags: list[str]
    expect_error: str


def test_multi(ctx: Ctx, path: Path) -> Result:
    """A directory test: main.py plus sibling modules, compared with python3 main.py run in that directory.
    `# expect-error:` makes the main file a compile-rejection test (no C file written)."""
    dirname = path.parent.name
    name = f"multi/{dirname}/main.py"
    with test_workdir(ctx, "multi", dirname) as wd:
        hdrs = read_run_headers(path)
        if hdrs.expect_error:
            csrc = wd / "out.c"
            p = sh([str(ctx.canopy), str(path), "--emit-c", str(csrc)], ctx.timeout)
            out = text(p.err + p.out).strip()
            if p.rc != 1:
                return Result("multi", name, "fail", f"expected exit 1, got {describe_rc(p)}:\n{out}")
            if csrc.exists():
                return Result("multi", name, "fail", "the compiler wrote the C file although the program must be rejected")
            errors = list(ERROR_LINE.finditer(text(p.err)))
            if not any(hdrs.expect_error in mm.group("msg") for mm in errors):
                return Result("multi", name, "fail", f"no error line contains {hdrs.expect_error!r}:\n{out}")
            return Result("multi", name, "pass")
        args = read_args(path)
        exp = run_cpython(ctx, path, path.parent, args, is_multi=True)
        if exp.rc is None or exp.rc < 0:
            return Result("multi", name, "fail", f"the test program itself is broken: python3 {describe_rc(exp)}")
        exe, err, warnings = compile_with_canopy(ctx, path, wd, hdrs.flags)
        if exe is None:
            return Result("multi", name, "fail", err)
        if warnings:
            return Result("multi", name, "fail", "unexpected warning(s) in a multi-file program:\n  " +
                          "\n  ".join(f"{ln}:{col}: {msg}" for ln, col, msg in warnings))
        max_mb, max_seconds = read_run_limits(path)
        got = sh([str(exe), *args], max_seconds or ctx.timeout, cwd=wd, max_rss=(max_mb << 20) if max_mb else None)
        report = compare_runs(exp, got)
        return Result("multi", name, "fail" if report else "pass", report)


def _canopy_build_and_run(
    ctx: Ctx,
    script: Path,
    wd: Path,
    *,
    env_args: list[str] | None = None,
    canopy_flags: list[str] | None = None,
) -> tuple[Proc | None, str]:
    """Build `script` with canopy (with optional `env` prefix args and extra CLI flags) and run the binary."""
    wd.mkdir(parents=True, exist_ok=True)
    exe = wd / "prog.bin"
    cmd = ["env", "-u", "PYTHONPATH", "-u", "VIRTUAL_ENV", *(env_args or []),
           str(ctx.canopy), str(script), "-o", str(exe), "--cc", ctx.cc, *(canopy_flags or [])]
    p = sh(cmd, 180, cwd=wd)
    if p.rc != 0 or not exe.is_file():
        return None, f"canopy build failed ({describe_rc(p)}):\n{text(p.err + p.out).strip()}"
    return sh([str(exe)], ctx.timeout, cwd=wd), ""


@clean_test_workdir
def test_multi_cli_path(ctx: Ctx) -> Result:
    """Importing a package, subpackage, and sibling module via repeatable --path DIR matches CPython."""
    name = "multi/search-path-cli"
    wd = workdir(ctx, "multi", "search-path-cli")
    ext1 = wd / "ext1"
    ext2 = wd / "ext2"
    (ext1 / "mypkg" / "sub").mkdir(parents=True)
    ext2.mkdir(parents=True)
    (ext1 / "mypkg" / "__init__.py").write_text("TAG = 'mypkg-init'\n", encoding="utf-8")
    (ext1 / "mypkg" / "sub" / "__init__.py").write_text("SUB_TAG = 'sub-init'\n", encoding="utf-8")
    (ext1 / "mypkg" / "sub" / "util.py").write_text(
        "def double(x: int) -> int:\n    return x * 2\n", encoding="utf-8",
    )
    (ext2 / "extra_mod.py").write_text("ANSWER = 99\n", encoding="utf-8")
    app = wd / "app"
    app.mkdir()
    script = app / "main.py"
    script.write_text(
        "import mypkg\n"
        "from mypkg.sub import util\n"
        "import extra_mod\n"
        "print(mypkg.TAG, mypkg.__package__, util.__name__, util.__package__, util.double(21), extra_mod.ANSWER)\n",
        encoding="utf-8",
    )
    py_path = os.pathsep.join([str(ext1), str(ext2)])
    exp = sh(["env", "-u", "VIRTUAL_ENV", "PYTHONHASHSEED=0", f"PYTHONPATH={py_path}",
              ctx.python, "-X", "utf8", "-B", str(script)], ctx.timeout, cwd=app)
    if exp.rc != 0:
        return Result("multi", name, "fail", f"python3 failed ({describe_rc(exp)}):\n{text(exp.err)}")
    got, err = _canopy_build_and_run(ctx, script, wd, canopy_flags=["--path", str(ext1), "--path", str(ext2)])
    if got is None:
        return Result("multi", name, "fail", err)
    report = compare_runs(exp, got)
    return Result("multi", name, "fail" if report else "pass", report)


@clean_test_workdir
def test_multi_pythonpath(ctx: Ctx) -> Result:
    """Importing packages via PYTHONPATH (multi-entry OS path-list separated, first wins) matches CPython."""
    name = "multi/search-path-pythonpath"
    wd = workdir(ctx, "multi", "search-path-pythonpath")
    pp1 = wd / "pp1"
    pp2 = wd / "pp2"
    (pp1 / "alpha").mkdir(parents=True)
    (pp2 / "beta").mkdir(parents=True)
    (pp1 / "alpha" / "__init__.py").write_text("V = 'from-pp1'\n", encoding="utf-8")
    (pp1 / "shared.py").write_text("WHO = 'pp1-wins'\n", encoding="utf-8")
    (pp2 / "shared.py").write_text("WHO = 'pp2-loses'\n", encoding="utf-8")
    (pp2 / "beta" / "__init__.py").write_text("V = 'from-pp2'\n", encoding="utf-8")
    app = wd / "app"
    app.mkdir()
    script = app / "main.py"
    script.write_text(
        "import alpha, beta, shared\n"
        "print(alpha.V, beta.V, shared.WHO)\n",
        encoding="utf-8",
    )
    py_path = os.pathsep.join([str(pp1), str(wd / "does_not_exist"), str(pp2)])
    exp = sh(["env", "-u", "VIRTUAL_ENV", "PYTHONHASHSEED=0", f"PYTHONPATH={py_path}",
              ctx.python, "-X", "utf8", "-B", str(script)], ctx.timeout, cwd=app)
    if exp.rc != 0:
        return Result("multi", name, "fail", f"python3 failed ({describe_rc(exp)}):\n{text(exp.err)}")
    got, err = _canopy_build_and_run(ctx, script, wd, env_args=[f"PYTHONPATH={py_path}"])
    if got is None:
        return Result("multi", name, "fail", err)
    report = compare_runs(exp, got)
    return Result("multi", name, "fail" if report else "pass", report)


@clean_test_workdir
def test_multi_site_pth(ctx: Ctx) -> Result:
    """VIRTUAL_ENV and venv PATH site-packages + .pth directory resolution (relative, absolute, comments, import lines)."""
    name = "multi/search-path-pth"
    wd = workdir(ctx, "multi", "search-path-pth")
    venv = wd / "venv"
    mk = sh([ctx.python, "-I", "-m", "venv", "--without-pip", str(venv)], 60, cwd=wd)
    if mk.rc != 0:
        return Result("multi", name, "fail", f"venv creation failed ({describe_rc(mk)}):\n{text(mk.err)}")
    vpy = venv / "bin" / "python3"
    sp_probe = sh([str(vpy), "-E", "-c", "import site; print(site.getsitepackages()[0])"], 30, cwd=wd)
    if sp_probe.rc != 0:
        return Result("multi", name, "fail", f"site-packages probe failed:\n{text(sp_probe.err)}")
    site_pkg = Path(text(sp_probe.out).strip())
    (site_pkg / "directpkg").mkdir(parents=True)
    (site_pkg / "directpkg" / "__init__.py").write_text("KIND = 'direct-site'\n", encoding="utf-8")
    rel_target = site_pkg.parent / "editable_src"
    (rel_target / "editpkg").mkdir(parents=True)
    (rel_target / "editpkg" / "__init__.py").write_text("NAME = 'editable'\n", encoding="utf-8")
    (rel_target / "editpkg" / "calc.py").write_text("def inc(n: int) -> int:\n    return n + 10\n", encoding="utf-8")
    abs_target = wd / "abs_pth_dir"
    abs_target.mkdir(parents=True)
    (abs_target / "abspkg.py").write_text("TAG = 'abs-pth'\n", encoding="utf-8")
    (site_pkg / "custom.pth").write_text(
        "# comment line should be ignored\n"
        "\n"
        "import sys\n"
        "../editable_src\n"
        f"{abs_target}\n"
        "nonexistent_dir_ignored\n",
        encoding="utf-8",
    )
    app = wd / "app"
    app.mkdir()
    script = app / "main.py"
    script.write_text(
        "import directpkg\n"
        "from editpkg import calc\n"
        "import abspkg\n"
        "print(directpkg.KIND, calc.inc(5), abspkg.TAG)\n",
        encoding="utf-8",
    )
    exp = sh(["env", "-u", "PYTHONPATH", "PYTHONHASHSEED=0", str(vpy), "-X", "utf8", "-B", str(script)], ctx.timeout, cwd=app)
    if exp.rc != 0:
        return Result("multi", name, "fail", f"venv python3 failed ({describe_rc(exp)}):\n{text(exp.err)}")
    # Mode 1: VIRTUAL_ENV set
    got1, err1 = _canopy_build_and_run(ctx, script, wd / "by_venv", env_args=[f"VIRTUAL_ENV={venv}"])
    if got1 is None:
        return Result("multi", name, "fail", f"VIRTUAL_ENV mode: {err1}")
    rep1 = compare_runs(exp, got1)
    if rep1:
        return Result("multi", name, "fail", f"VIRTUAL_ENV mode differed:\n{rep1}")
    # Mode 2: venv bin on PATH without VIRTUAL_ENV
    path_env = f"{venv / 'bin'}{os.pathsep}{os.environ.get('PATH', '')}"
    got2, err2 = _canopy_build_and_run(ctx, script, wd / "by_path", env_args=[f"PATH={path_env}"])
    if got2 is None:
        return Result("multi", name, "fail", f"venv PATH mode: {err2}")
    rep2 = compare_runs(exp, got2)
    return Result("multi", name, "fail" if rep2 else "pass", rep2)


@clean_test_workdir
def test_multi_namespace_split(ctx: Ctx) -> Result:
    """PEP 420 multi-portion namespace package split across search paths, plus regular package beating namespace dir."""
    name = "multi/search-path-namespace"
    wd = workdir(ctx, "multi", "search-path-namespace")
    d1 = wd / "d1"
    d2 = wd / "d2"
    (d1 / "splitns").mkdir(parents=True)
    (d2 / "splitns" / "deep").mkdir(parents=True)
    (d1 / "splitns" / "part_a.py").write_text("A = 'from-d1'\n", encoding="utf-8")
    (d2 / "splitns" / "part_b.py").write_text("B = 'from-d2'\n", encoding="utf-8")
    (d2 / "splitns" / "deep" / "leaf.py").write_text("L = 'deep-leaf'\n", encoding="utf-8")
    # Namespace dir in d1 must lose to a regular package in d2 (PEP 420)
    (d1 / "reg_wins").mkdir(parents=True)
    (d2 / "reg_wins").mkdir(parents=True)
    (d2 / "reg_wins" / "__init__.py").write_text("WHO = 'regular-package'\n", encoding="utf-8")
    app = wd / "app"
    app.mkdir()
    script = app / "main.py"
    script.write_text(
        "import splitns.part_a\n"
        "import splitns.part_b\n"
        "from splitns.deep import leaf\n"
        "import reg_wins\n"
        "print(splitns.__name__, splitns.__package__, splitns.part_a.A, splitns.part_b.B, leaf.L, reg_wins.WHO)\n",
        encoding="utf-8",
    )
    py_path = os.pathsep.join([str(d1), str(d2)])
    exp = sh(["env", "-u", "VIRTUAL_ENV", "PYTHONHASHSEED=0", f"PYTHONPATH={py_path}",
              ctx.python, "-X", "utf8", "-B", str(script)], ctx.timeout, cwd=app)
    if exp.rc != 0:
        return Result("multi", name, "fail", f"python3 failed ({describe_rc(exp)}):\n{text(exp.err)}")
    got, err = _canopy_build_and_run(ctx, script, wd, canopy_flags=["--path", str(d1), "--path", str(d2)])
    if got is None:
        return Result("multi", name, "fail", err)
    report = compare_runs(exp, got)
    return Result("multi", name, "fail" if report else "pass", report)


@clean_test_workdir
def test_multi_precedence(ctx: Ctx) -> Result:
    """Precedence: script dir > --path > PYTHONPATH > stdlib Lib/ & native math > site-packages."""
    name = "multi/search-path-precedence"
    wd = workdir(ctx, "multi", "search-path-precedence")
    venv = wd / "venv"
    mk = sh([ctx.python, "-I", "-m", "venv", "--without-pip", str(venv)], 60, cwd=wd)
    if mk.rc != 0:
        return Result("multi", name, "fail", f"venv creation failed ({describe_rc(mk)}):\n{text(mk.err)}")
    vpy = venv / "bin" / "python3"
    sp_probe = sh([str(vpy), "-E", "-c", "import site; print(site.getsitepackages()[0])"], 30, cwd=wd)
    site_pkg = Path(text(sp_probe.out).strip())
    cli_dir = wd / "cli_dir"
    env_dir = wd / "env_dir"
    app = wd / "app"
    for d in (cli_dir, env_dir, app):
        d.mkdir(parents=True)
    # 1. Script dir beats --path, PYTHONPATH, site-packages
    (app / "m_script.py").write_text("SRC = 'script'\n", encoding="utf-8")
    (cli_dir / "m_script.py").write_text("SRC = 'cli'\n", encoding="utf-8")
    (env_dir / "m_script.py").write_text("SRC = 'env'\n", encoding="utf-8")
    (site_pkg / "m_script.py").write_text("SRC = 'site'\n", encoding="utf-8")
    # 2. --path beats PYTHONPATH and site-packages
    (cli_dir / "m_cli.py").write_text("SRC = 'cli'\n", encoding="utf-8")
    (env_dir / "m_cli.py").write_text("SRC = 'env'\n", encoding="utf-8")
    (site_pkg / "m_cli.py").write_text("SRC = 'site'\n", encoding="utf-8")
    # 3. PYTHONPATH beats stdlib Lib/ (bisect) and site-packages
    (env_dir / "bisect.py").write_text("SRC = 'env-shadow-bisect'\n", encoding="utf-8")
    (site_pkg / "bisect.py").write_text("SRC = 'site-bisect'\n", encoding="utf-8")
    # 4. Stdlib Lib/ (heapq) and native math beat site-packages
    (site_pkg / "heapq.py").write_text("def nsmallest(n: int, xs: list[int]) -> list[int]:\n    return [-1]\n", encoding="utf-8")
    (site_pkg / "math.py").write_text("def sqrt(x: float) -> float:\n    return -999.0\n", encoding="utf-8")
    # 5. site-packages provides modules absent from higher tiers
    (site_pkg / "only_site.py").write_text("SRC = 'site'\n", encoding="utf-8")
    script = app / "main.py"
    script.write_text(
        "import m_script, m_cli, bisect, heapq, math, only_site\n"
        "print(m_script.SRC, m_cli.SRC, bisect.SRC, heapq.nsmallest(2, [5, 1, 3]), math.sqrt(9.0), only_site.SRC)\n",
        encoding="utf-8",
    )
    # CPython oracle with cli_dir before env_dir in PYTHONPATH, running inside venv
    py_path = os.pathsep.join([str(cli_dir), str(env_dir)])
    exp = sh(["env", "PYTHONHASHSEED=0", f"PYTHONPATH={py_path}", str(vpy), "-X", "utf8", "-B", str(script)],
             ctx.timeout, cwd=app)
    if exp.rc != 0:
        return Result("multi", name, "fail", f"venv python3 failed ({describe_rc(exp)}):\n{text(exp.err)}")
    got, err = _canopy_build_and_run(
        ctx, script, wd,
        env_args=[f"PYTHONPATH={env_dir}", f"VIRTUAL_ENV={venv}"],
        canopy_flags=["--path", str(cli_dir)],
    )
    if got is None:
        return Result("multi", name, "fail", err)
    report = compare_runs(exp, got)
    return Result("multi", name, "fail" if report else "pass", report)


@clean_test_workdir
def test_multi_third_party_cache(ctx: Ctx) -> Result:
    """Per-module .o caching populates tu-*.o for third-party packages, hits on warm rebuild and across programs, and invalidates on edit."""
    name = "multi/search-path-cache"
    wd = workdir(ctx, "multi", "search-path-cache")
    ext = wd / "ext"
    (ext / "tp_pkg").mkdir(parents=True)
    (ext / "tp_pkg" / "__init__.py").write_text("BASE = 10\n", encoding="utf-8")
    ops_py = ext / "tp_pkg" / "ops.py"
    ops_py.write_text("def compute(x: int) -> int:\n    return x * 3 + 1\n", encoding="utf-8")
    (ext / "tp_pkg" / "vec.py").write_text("def dot2(a: int, b: int, c: int, d: int) -> int:\n    return a * c + b * d\n", encoding="utf-8")
    app = wd / "app"
    app.mkdir()
    main1 = app / "main1.py"
    main1.write_text(
        "import tp_pkg\n"
        "from tp_pkg import ops, vec\n"
        "print(tp_pkg.BASE, ops.compute(7), vec.dot2(2, 3, 4, 5))\n",
        encoding="utf-8",
    )
    main2 = app / "main2.py"
    main2.write_text(
        "from tp_pkg import ops, vec\n"
        "print('prog2', ops.compute(10), vec.dot2(1, 2, 3, 4))\n",
        encoding="utf-8",
    )
    cache = wd / "cache"
    cache.mkdir()
    exe1 = wd / "main1.bin"
    exe2 = wd / "main2.bin"
    base_env = ["env", "-u", "PYTHONPATH", "-u", "VIRTUAL_ENV", "CANOPY_SPLIT_STRICT=1", f"CANOPY_CACHE_DIR={cache}"]

    # Cold build of main1
    p1 = sh([*base_env, str(ctx.canopy), str(main1), "--path", str(ext), "-o", str(exe1), "--cc", ctx.cc, "--progress"], 180, cwd=wd)
    if p1.rc != 0 or not exe1.is_file():
        return Result("multi", name, "fail", f"cold build failed ({describe_rc(p1)}):\n{text(p1.err + p1.out).strip()}")
    tu_cold = {f.name for f in cache.glob("tu-*.o")}
    if len(tu_cold) < 3:
        return Result("multi", name, "fail", f"expected >=3 tu-*.o entries after cold build, got {len(tu_cold)}")
    exp1 = sh(["env", "-u", "VIRTUAL_ENV", "PYTHONHASHSEED=0", f"PYTHONPATH={ext}", ctx.python, "-X", "utf8", "-B", str(main1)], ctx.timeout, cwd=app)
    rep1 = compare_runs(exp1, sh([str(exe1)], ctx.timeout, cwd=wd))
    if rep1:
        return Result("multi", name, "fail", f"cold run differed:\n{rep1}")

    # Warm rebuild of main1: zero new tu-*.o entries, every module reused from cache
    p2 = sh([*base_env, str(ctx.canopy), str(main1), "--path", str(ext), "-o", str(exe1), "--cc", ctx.cc, "--progress"], 180, cwd=wd)
    if p2.rc != 0:
        return Result("multi", name, "fail", f"warm rebuild failed ({describe_rc(p2)}):\n{text(p2.err + p2.out).strip()}")
    tu_warm = {f.name for f in cache.glob("tu-*.o")}
    if tu_warm != tu_cold:
        return Result("multi", name, "fail", f"warm rebuild created {len(tu_warm - tu_cold)} unexpected tu-*.o entries")
    warm_err = text(p2.err)
    if "0 compiled" not in warm_err or "reused from the cache" not in warm_err:
        return Result("multi", name, "fail", f"expected full cache hit in warm progress output:\n{warm_err}")

    # Second program importing the same third-party package: reuses third-party tu-*.o files
    p3 = sh([*base_env, str(ctx.canopy), str(main2), "--path", str(ext), "-o", str(exe2), "--cc", ctx.cc, "--progress"], 180, cwd=wd)
    if p3.rc != 0 or not exe2.is_file():
        return Result("multi", name, "fail", f"main2 build failed ({describe_rc(p3)}):\n{text(p3.err + p3.out).strip()}")
    p3_err = text(p3.err)
    if "reused from the cache" not in p3_err:
        return Result("multi", name, "fail", f"expected main2 to reuse cached third-party modules:\n{p3_err}")
    exp2 = sh(["env", "-u", "VIRTUAL_ENV", "PYTHONHASHSEED=0", f"PYTHONPATH={ext}", ctx.python, "-X", "utf8", "-B", str(main2)], ctx.timeout, cwd=app)
    rep2 = compare_runs(exp2, sh([str(exe2)], ctx.timeout, cwd=wd))
    if rep2:
        return Result("multi", name, "fail", f"main2 run differed:\n{rep2}")

    # Edit third-party module ops.py and rebuild main1: output updates and matches CPython
    ops_py.write_text("def compute(x: int) -> int:\n    return x * 5 + 2\n", encoding="utf-8")
    p4 = sh([*base_env, str(ctx.canopy), str(main1), "--path", str(ext), "-o", str(exe1), "--cc", ctx.cc, "--progress"], 180, cwd=wd)
    if p4.rc != 0:
        return Result("multi", name, "fail", f"edited rebuild failed ({describe_rc(p4)}):\n{text(p4.err + p4.out).strip()}")
    exp3 = sh(["env", "-u", "VIRTUAL_ENV", "PYTHONHASHSEED=0", f"PYTHONPATH={ext}", ctx.python, "-X", "utf8", "-B", str(main1)], ctx.timeout, cwd=app)
    rep3 = compare_runs(exp3, sh([str(exe1)], ctx.timeout, cwd=wd))
    return Result("multi", name, "fail" if rep3 else "pass", rep3)


@clean_test_workdir
def test_multi_third_party_c_fallback(ctx: Ctx) -> Result:
    """Third-party packages (via --path and site-packages) take except ImportError for unsupported CPython C modules and match python3."""
    name = "multi/third-party-c-fallback"
    wd = workdir(ctx, "multi", "third-party-c-fallback")
    ext = wd / "ext"
    (ext / "tp_accel").mkdir(parents=True)
    # Mirror real third-party accelerator patterns (like mpmath/sympy): try CPython C modules / C wrappers with pure-Python twins.
    (ext / "tp_accel" / "__init__.py").write_text(
        "try:\n"
        "    import zlib\n"
        "    def adler32_ascii(s: str) -> int:\n"
        "        return zlib.adler32(s.encode('ascii'))\n"
        "except ImportError:\n"
        "    def adler32_ascii(s: str) -> int:\n"
        "        a = 1\n"
        "        b = 0\n"
        "        for ch in s:\n"
        "            a = (a + ord(ch)) % 65521\n"
        "            b = (b + a) % 65521\n"
        "        return (b << 16) | a\n"
        "else:\n"
        "    _HAS_ZLIB_DOC = zlib.__name__\n"
        "\n"
        "try:\n"
        "    from _json import encode_basestring_ascii as _enc\n"
        "except ModuleNotFoundError:\n"
        "    def _enc(s: str) -> str:\n"
        "        return '\"' + s + '\"'\n"
        "\n"
        "try:\n"
        "    import bz2\n"
        "    _BZ_OK = len(bz2.__name__) > 0\n"
        "except (ImportError, OSError):\n"
        "    _BZ_OK = True\n"
        "\n"
        "def func_level_c_fallback(n: int) -> int:\n"
        "    try:\n"
        "        import _decimal\n"
        "        _ = _decimal.__name__\n"
        "        return n * 2\n"
        "    except ImportError:\n"
        "        return n * 2\n"
        "\n"
        "def run_all() -> str:\n"
        "    return f'{adler32_ascii(\"hello\")}|{_enc(\"ok\")}|{_BZ_OK}|{func_level_c_fallback(21)}'\n",
        encoding="utf-8",
    )
    app = wd / "app"
    app.mkdir()
    script = app / "main.py"
    script.write_text(
        "import tp_accel\n"
        "print(tp_accel.run_all())\n",
        encoding="utf-8",
    )
    exp = sh(["env", "-u", "VIRTUAL_ENV", "PYTHONHASHSEED=0", f"PYTHONPATH={ext}",
              ctx.python, "-X", "utf8", "-B", str(script)], ctx.timeout, cwd=app)
    if exp.rc != 0:
        return Result("multi", name, "fail", f"python3 failed ({describe_rc(exp)}):\n{text(exp.err)}")
    # Mode 1: --path
    got1, err1 = _canopy_build_and_run(ctx, script, wd / "by_cli", canopy_flags=["--path", str(ext)])
    if got1 is None:
        return Result("multi", name, "fail", f"--path mode: {err1}")
    rep1 = compare_runs(exp, got1)
    if rep1:
        return Result("multi", name, "fail", f"--path mode differed:\n{rep1}")
    # Mode 2: PYTHONPATH
    got2, err2 = _canopy_build_and_run(ctx, script, wd / "by_env", env_args=[f"PYTHONPATH={ext}"])
    if got2 is None:
        return Result("multi", name, "fail", f"PYTHONPATH mode: {err2}")
    rep2 = compare_runs(exp, got2)
    return Result("multi", name, "fail" if rep2 else "pass", rep2)


@clean_test_workdir
def test_multi_third_party_ext_fallback(ctx: Ctx) -> Result:
    """Third-party packages cleanly take except ImportError for on-disk .so/.cpython-*.so/.pyd C extensions and C-extension packages."""
    name = "multi/third-party-ext-fallback"
    wd = workdir(ctx, "multi", "third-party-ext-fallback")
    venv = wd / "venv"
    mk = sh([ctx.python, "-I", "-m", "venv", "--without-pip", str(venv)], 60, cwd=wd)
    if mk.rc != 0:
        return Result("multi", name, "fail", f"venv creation failed ({describe_rc(mk)}):\n{text(mk.err)}")
    vpy = venv / "bin" / "python3"
    sp_probe = sh([str(vpy), "-E", "-c", "import site; print(site.getsitepackages()[0])"], 30, cwd=wd)
    if sp_probe.rc != 0:
        return Result("multi", name, "fail", f"site-packages probe failed:\n{text(sp_probe.err)}")
    site_pkg = Path(text(sp_probe.out).strip())
    ext_suffix = importlib.machinery.EXTENSION_SUFFIXES[0]
    # 1. Top-level tagged C extension (like gmpy2.cpython-315-*.so), plain .so, and .pyd
    (site_pkg / f"fake_gmpy2{ext_suffix}").write_bytes(b"not a real shared object\n")
    (site_pkg / "fake_plain.so").write_bytes(b"not a real shared object\n")
    (site_pkg / "fake_win.pyd").write_bytes(b"not a real pyd\n")
    # 2. C-extension package on disk (like numpy) whose __init__.py has an unguarded C-extension submodule import
    (site_pkg / "fake_numpy").mkdir(parents=True)
    (site_pkg / "fake_numpy" / "__init__.py").write_text(
        "from . import _multiarray_umath\n"
        "def array(xs: list[int]) -> list[int]:\n"
        "    return _multiarray_umath.array(xs)\n",
        encoding="utf-8",
    )
    (site_pkg / "fake_numpy" / f"_multiarray_umath{ext_suffix}").write_bytes(b"not a real shared object\n")
    # 3. Pure-Python third-party package with optional C extensions (direct, submodule, and C-extension package)
    (site_pkg / "tp_math").mkdir(parents=True)
    (site_pkg / "tp_math" / "_speedups.so").write_bytes(b"not a real shared object\n")
    (site_pkg / "tp_math" / "__init__.py").write_text(
        "try:\n"
        "    import fake_gmpy2\n"
        "    GMPY = fake_gmpy2.version()\n"
        "except ImportError:\n"
        "    GMPY = 'pure-gmpy'\n"
        "else:\n"
        "    GMPY = 'unexpected-else'\n"
        "\n"
        "try:\n"
        "    import fake_plain\n"
        "    PLAIN = fake_plain.tag()\n"
        "except ImportError:\n"
        "    PLAIN = 'pure-plain'\n"
        "\n"
        "try:\n"
        "    import fake_win\n"
        "    WIN = fake_win.tag()\n"
        "except ModuleNotFoundError:\n"
        "    WIN = 'pure-win'\n"
        "\n"
        "try:\n"
        "    from . import _speedups\n"
        "    SPEED = _speedups.fast()\n"
        "except ImportError:\n"
        "    SPEED = 'pure-speed'\n"
        "\n"
        "try:\n"
        "    from tp_math._speedups import accel\n"
        "    ACCEL = accel()\n"
        "except ImportError:\n"
        "    ACCEL = 'pure-accel'\n"
        "\n"
        "try:\n"
        "    import fake_numpy\n"
        "    NUMPY = fake_numpy.array([1, 2])\n"
        "except ImportError:\n"
        "    NUMPY = [0]\n"
        "\n"
        "def probe_in_func() -> str:\n"
        "    try:\n"
        "        import fake_numpy\n"
        "        return str(fake_numpy.array([9]))\n"
        "    except ImportError:\n"
        "        return 'func-fallback'\n"
        "\n"
        "SUMMARY = f'{GMPY}|{PLAIN}|{WIN}|{SPEED}|{ACCEL}|{NUMPY}|{probe_in_func()}'\n",
        encoding="utf-8",
    )
    app = wd / "app"
    app.mkdir()
    script = app / "main.py"
    script.write_text(
        "import tp_math\n"
        "print(tp_math.SUMMARY)\n",
        encoding="utf-8",
    )
    exp = sh(["env", "-u", "PYTHONPATH", "PYTHONHASHSEED=0", str(vpy), "-X", "utf8", "-B", str(script)],
             ctx.timeout, cwd=app)
    if exp.rc != 0:
        return Result("multi", name, "fail", f"venv python3 failed ({describe_rc(exp)}):\n{text(exp.err)}")
    # Mode 1: VIRTUAL_ENV site-packages
    got1, err1 = _canopy_build_and_run(ctx, script, wd / "by_venv", env_args=[f"VIRTUAL_ENV={venv}"])
    if got1 is None:
        return Result("multi", name, "fail", f"VIRTUAL_ENV mode: {err1}")
    rep1 = compare_runs(exp, got1)
    if rep1:
        return Result("multi", name, "fail", f"VIRTUAL_ENV mode differed:\n{rep1}")
    # Mode 2: --path pointing directly at site-packages
    got2, err2 = _canopy_build_and_run(ctx, script, wd / "by_path", canopy_flags=["--path", str(site_pkg)])
    if got2 is None:
        return Result("multi", name, "fail", f"--path mode: {err2}")
    rep2 = compare_runs(exp, got2)
    return Result("multi", name, "fail" if rep2 else "pass", rep2)


@clean_test_workdir
def test_multi_third_party_ext_reject(ctx: Ctx) -> Result:
    """Unguarded C-extension imports (and user-root guarded C-extension imports) emit clear compile errors naming the module."""
    name = "multi/third-party-ext-reject"
    wd = workdir(ctx, "multi", "third-party-ext-reject")
    ext = wd / "ext"
    ext.mkdir(parents=True)
    ext_suffix = importlib.machinery.EXTENSION_SUFFIXES[0]
    (ext / f"native_top{ext_suffix}").write_bytes(b"not a real shared object\n")
    (ext / "pkg_unguarded_top").mkdir()
    (ext / "pkg_unguarded_top" / "__init__.py").write_text("import native_top\n", encoding="utf-8")
    (ext / "pkg_unguarded_sub").mkdir()
    (ext / "pkg_unguarded_sub" / "_native_sub.so").write_bytes(b"not a real shared object\n")
    (ext / "pkg_unguarded_sub" / "__init__.py").write_text("from . import _native_sub\n", encoding="utf-8")
    (ext / "pkg_unguarded_cmod").mkdir()
    (ext / "pkg_unguarded_cmod" / "__init__.py").write_text("import mmap\n", encoding="utf-8")
    app = wd / "app"
    app.mkdir()
    cases = [
        ("unguarded_top_ext", "import pkg_unguarded_top\n", ["native_top", "C extension module"]),
        ("unguarded_sub_ext", "import pkg_unguarded_sub\n", ["pkg_unguarded_sub._native_sub", "C extension module"]),
        ("unguarded_c_mod", "import pkg_unguarded_cmod\n", ["mmap", "it is a C module in CPython"]),
        ("user_root_guarded_ext", "try:\n    import native_top\nexcept ImportError:\n    print('fb')\n", ["native_top", "C extension module"]),
    ]
    for tag, src, expected_subs in cases:
        script = app / f"{tag}.py"
        script.write_text(src, encoding="utf-8")
        out_c = wd / f"{tag}.c"
        cmd = ["env", "-u", "PYTHONPATH", "-u", "VIRTUAL_ENV",
               str(ctx.canopy), str(script), "--path", str(ext), "--emit-c", str(out_c)]
        p = sh(cmd, 60, cwd=wd)
        err = text(p.err + p.out).strip()
        if p.rc != 1 or out_c.exists():
            return Result("multi", name, "fail", f"case {tag}: expected compile error (rc=1, no C output), got rc={p.rc}:\n{err}")
        for sub in expected_subs:
            if sub not in err:
                return Result("multi", name, "fail", f"case {tag}: expected {sub!r} in error:\n{err}")
    return Result("multi", name, "pass")


@clean_test_workdir
def test_multi_third_party_mpmath_patterns(ctx: Ctx) -> Result:
    """Self-contained third-party package patterns exercised by real scientific libraries (mpmath):
    unmangled decorated __name__, mod.__dict__/sys.modules[__name__]/globals(), dynamic module attrs,
    math functions as values (including 1- & 2-arg math.log), version_info guards, function-local
    builtins alias rebinding, function-level C-extension deferral, round(*args), and sibling cycles."""
    name = "multi/third-party-mpmath-patterns"
    wd = workdir(ctx, "multi", "third-party-mpmath-patterns")
    ext = wd / "ext"
    pkg = ext / "sci_pkg"
    pkg.mkdir(parents=True)
    ext_suffix = importlib.machinery.EXTENSION_SUFFIXES[0]
    (ext / f"fake_np{ext_suffix}").write_bytes(b"not a real shared object\n")
    (pkg / "__init__.py").write_text(
        "from . import core, helper\n"
        "core.injected = 'ok'\n"
        "RESULT = core.run_all()\n",
        encoding="utf-8",
    )
    (pkg / "helper.py").write_text(
        "def bump(x):\n"
        "    from .core import SCALE\n"
        "    return x * SCALE\n",
        encoding="utf-8",
    )
    (pkg / "core.py").write_text(
        "import math\n"
        "import sys\n"
        "from . import helper\n"
        "\n"
        "SCALE = 3\n"
        "REGISTRY = {}\n"
        "\n"
        "if sys.version_info[0] < 3:\n"
        "    python3 = False\n"
        "else:\n"
        "    python3 = True\n"
        "\n"
        "if not python3:\n"
        "    DEAD_VAL = nonexistent_py2_builtin(1)\n"
        "\n"
        "try:\n"
        "    _intern = intern\n"
        "except NameError:\n"
        "    _intern = sys.intern\n"
        "\n"
        "def register(fn):\n"
        "    REGISTRY[fn.__name__] = fn\n"
        "    return fn\n"
        "\n"
        "@register\n"
        "def compute(x, type=2):\n"
        "    return x ** 0.5 + type\n"
        "\n"
        "def check_builtins_rebind(flag):\n"
        "    import builtins as m\n"
        "    if flag:\n"
        "        m = {'len': len}\n"
        "        return m['len']([1, 2, 3])\n"
        "    return m.len([1, 2])\n"
        "\n"
        "def optional_np():\n"
        "    import fake_np\n"
        "    return fake_np.zeros(2)\n"
        "\n"
        "def run_all():\n"
        "    log_fn = math.log\n"
        "    sinh_fn = math.sinh\n"
        "    me = sys.modules[__name__]\n"
        "    g = globals()\n"
        "    args = (3.14159, 2)\n"
        "    try:\n"
        "        optional_np()\n"
        "        np_res = 'loaded'\n"
        "    except ImportError:\n"
        "        np_res = 'deferred'\n"
        "    return (\n"
        "        sorted(REGISTRY.keys()),\n"
        "        round(REGISTRY['compute'](9.0), 6),\n"
        "        round(log_fn(8.0, 2.0), 6),\n"
        "        round(log_fn(1.0), 6),\n"
        "        round(sinh_fn(0.0), 6),\n"
        "        round(*args),\n"
        "        me.__dict__['injected'],\n"
        "        g['SCALE'],\n"
        "        bool(me.__file__.endswith('core.py')),\n"
        "        _intern('abc'),\n"
        "        check_builtins_rebind(False),\n"
        "        check_builtins_rebind(True),\n"
        "        helper.bump(7),\n"
        "        np_res,\n"
        "    )\n",
        encoding="utf-8",
    )
    app = wd / "app"
    app.mkdir()
    script = app / "main.py"
    script.write_text("import sci_pkg\nprint(sci_pkg.RESULT)\n", encoding="utf-8")
    exp = sh(["env", "-u", "VIRTUAL_ENV", f"PYTHONPATH={ext}", "PYTHONHASHSEED=0",
              ctx.python, "-X", "utf8", "-B", str(script)], ctx.timeout, cwd=app)
    if exp.rc != 0:
        return Result("multi", name, "fail", f"python3 failed ({describe_rc(exp)}):\n{text(exp.err)}")
    got, err = _canopy_build_and_run(ctx, script, wd / "run", canopy_flags=["--path", str(ext)])
    if got is None:
        return Result("multi", name, "fail", err)
    rep = compare_runs(exp, got)
    return Result("multi", name, "fail" if rep else "pass", rep)


@clean_test_workdir
def test_multi_third_party_sys_argv_slice(ctx: Ctx) -> Result:
    """Third-party / CPython Lib modules (such as Lib/pdb.py) may mutate sys.argv via slice/item assignment."""
    name = "multi/third-party-sys-argv-slice"
    wd = workdir(ctx, "multi", "third-party-sys-argv-slice")
    ext = wd / "ext"
    ext.mkdir(parents=True)
    (ext / "tp_argv.py").write_text(
        "import sys\n"
        "def rewrite():\n"
        "    saved = sys.argv[:]\n"
        "    sys.argv[:] = ['prog', 'a', 'b']\n"
        "    out = list(sys.argv[1:])\n"
        "    sys.argv[:] = saved\n"
        "    return out\n",
        encoding="utf-8",
    )
    app = wd / "app"
    app.mkdir()
    script = app / "main.py"
    script.write_text("import tp_argv\nprint(tp_argv.rewrite())\n", encoding="utf-8")
    exp = sh(["env", "-u", "VIRTUAL_ENV", f"PYTHONPATH={ext}", "PYTHONHASHSEED=0",
              ctx.python, "-X", "utf8", "-B", str(script)], ctx.timeout, cwd=app)
    if exp.rc != 0:
        return Result("multi", name, "fail", f"python3 failed ({describe_rc(exp)}):\n{text(exp.err)}")
    got, err = _canopy_build_and_run(ctx, script, wd / "run", canopy_flags=["--path", str(ext)])
    if got is None:
        return Result("multi", name, "fail", err)
    rep = compare_runs(exp, got)
    return Result("multi", name, "fail" if rep else "pass", rep)


def read_run_headers(path: Path) -> RunHeaders:
    """Leading comment block headers for warning tests:
        # warning: <line>: <substring>   (repeatable; exact set must match, in any order)
        # warning-col: <line>: <col>     (repeatable; a warning must be reported at that column)
        # flag: <arg>                    (repeatable; extra canopy flags, shlex syntax)
        # expect-error: <substring>      (the build must exit 1 with no C file)
    """
    warnings: list[tuple[int, str]] = []
    warning_cols: list[tuple[int, int]] = []
    flags: list[str] = []
    expect_error = ""
    with path.open(encoding="utf-8") as f:
        for line in f:
            if not line.startswith("#"):
                break
            s = line.rstrip("\r\n")
            m = WARN_HEADER.match(s)
            if m:
                warnings.append((int(m.group("line")), m.group("text")))
                continue
            m = WARN_COL_HEADER.match(s)
            if m:
                warning_cols.append((int(m.group("line")), int(m.group("col"))))
                continue
            m = FLAG_HEADER.match(s)
            if m:
                flags += shlex.split(m.group("args"))
                continue
            m = EXPECT_ERROR.match(s)
            if m:
                expect_error = m.group("sub")
    return RunHeaders(warnings, warning_cols, flags, expect_error)


def parse_warnings(p: Proc, path: Path) -> list[tuple[int, int, str]]:
    """`file:line:col: warning: message` lines in the compiler's stderr for this source file."""
    found: list[tuple[int, int, str]] = []
    for m in WARN_LINE.finditer(text(p.err)):
        if Path(m.group("file")).name == path.name:
            found.append((int(m.group("line")), int(m.group("col")), m.group("msg")))
    return found


def compare_warnings(expected: list[tuple[int, str]], actual: list[tuple[int, int, str]]) -> list[str]:
    """Exact set comparison: every expected (line, substring) must match one warning on that line, and
    no warning may be unexpected."""
    used = [False] * len(actual)
    missing: list[str] = []
    for ln, sub in expected:
        hit = -1
        for i, (al, _ac, am) in enumerate(actual):
            if not used[i] and al == ln and sub in am:
                hit = i
                break
        if hit < 0:
            missing.append(f"{ln}: {sub}")
        else:
            used[hit] = True
    unexpected = [f"{al}:{ac}: {am}" for i, (al, ac, am) in enumerate(actual) if not used[i]]
    problems: list[str] = []
    if missing:
        problems.append("missing expected warning(s):\n  " + "\n  ".join(missing))
    if unexpected:
        problems.append("unexpected warning(s):\n  " + "\n  ".join(unexpected))
    return problems


@clean_test_workdir
def test_warnings(ctx: Ctx, path: Path) -> Result:
    """tests/warnings programs: check the exact warning set, then compile and compare with python3.
    `# expect-error:` programs must fail to emit C (exit 1, no output file)."""
    name = f"warnings/{path.name}"
    wd = workdir(ctx, "warnings", path.name)
    hdrs = read_run_headers(path)
    csrc = wd / "out.c"
    exe = wd / "out.bin"
    p = sh([str(ctx.canopy), str(path), "--emit-c", str(csrc), *hdrs.flags], ctx.timeout)
    out = text(p.err + p.out).strip()
    if hdrs.expect_error:
        report = ""
        if p.rc != 1:
            report = f"expected exit 1, got {describe_rc(p)}:\n{out}"
        elif csrc.exists():
            report = "the compiler wrote the C file although warnings were errors"
        else:
            nlines = len(path.read_text(encoding="utf-8").split("\n"))
            errors = list(ERROR_LINE.finditer(text(p.err)))
            ok = any(hdrs.expect_error in mm.group("msg") and Path(mm.group("file")).name == path.name
                     and 1 <= int(mm.group("line")) <= nlines for mm in errors)
            if not ok:
                report = f"no error line for {path.name} contains {hdrs.expect_error!r}:\n{out}"
        return Result("warnings", name, "fail" if report else "pass", report)
    if p.rc != 0:
        return Result("warnings", name, "fail",
                      f"canopy --emit-c failed ({describe_rc(p)}); it must accept this program:\n{out}")
    if not csrc.is_file():
        return Result("warnings", name, "fail", "canopy exited 0 but wrote no C file")
    actual = parse_warnings(p, path)
    problems = compare_warnings(hdrs.warnings, actual)
    for ln, col in hdrs.warning_cols:
        if not any(al == ln and ac == col for al, ac, _am in actual):
            got = ", ".join(f"{al}:{ac}" for al, ac, _am in actual if al == ln)
            problems.append(f"expected a warning at {ln}:{col}; warnings on line {ln}: {got or 'none'}")
    if problems:
        return Result("warnings", name, "fail", "\n".join(problems))
    c_text = csrc.read_text(encoding="utf-8", errors="replace")
    ext_objs, ext_libs, ext_err = ext_link_args(ctx, c_text)
    if ext_err:
        return Result("warnings", name, "fail", ext_err)
    cc = sh([ctx.cc, *ctx.cflags, f"-I{ctx.runtime}", str(csrc), str(ctx.rt_obj), *ext_objs, "-lm", *ext_libs, "-o", str(exe)], 120)
    if cc.rc != 0:
        return Result("warnings", name, "fail",
                      f"generated C failed to compile with {' '.join(ctx.cflags)} ({describe_rc(cc)}):\n{tail(cc.err, 25)}")
    args = read_args(path)
    exp = run_cpython(ctx, path, wd, args)
    if exp.rc is None or exp.rc < 0:
        return Result("warnings", name, "fail", f"the test program itself is broken: python3 {describe_rc(exp)}")
    got = sh([str(exe), *args], ctx.timeout, cwd=wd)
    report = compare_runs(exp, got)
    return Result("warnings", name, "fail" if report else "pass", report)


@clean_test_workdir
def test_warning_error_driver(ctx: Ctx, path: Path) -> Result:
    """The real driver with -Werror must exit non-zero and leave no binary behind."""
    name = f"warnings/error-driver {path.name} (-Werror writes no binary)"
    wd = workdir(ctx, "warnings", "error-driver-" + path.name)
    exe = wd / "out.bin"
    p = sh([str(ctx.canopy), str(path), "-o", str(exe), "-Werror", "--cc", ctx.cc], 180, cwd=wd)
    out = text(p.err + p.out).strip()
    report = ""
    if p.rc == 0:
        report = "expected a non-zero exit code with -Werror"
    elif exe.exists():
        report = "the binary was written although -Werror was given"
    elif ": error: " not in text(p.err) or "Person.age is int" not in text(p.err):
        report = f"expected an error diagnostic naming Person.age:\n{out}"
    return Result("warnings", name, "fail" if report else "pass", report)


@clean_test_workdir
def test_copied_binary(ctx: Ctx, path: Path) -> Result:
    """The canopy executable alone, copied into an empty directory (no runtime/ near it) with no
    CANOPY_RUNTIME set, must build a program that behaves like CPython: the runtime is embedded."""
    name = f"smoke/copied-binary {path.name} (canopy copied alone, no CANOPY_RUNTIME)"
    wd = workdir(ctx, "smoke", "copied-binary-" + path.name)
    exp = run_cpython(ctx, path, wd)
    exe = wd / "driver.bin"
    lonely = wd / "bin"
    lonely.mkdir(exist_ok=True)
    copy = lonely / "canopy"
    shutil.copy2(ctx.canopy, copy)
    p = sh(["env", "-u", "CANOPY_RUNTIME", str(copy), str(path), "-o", str(exe), "--cc", ctx.cc], 180, cwd=wd)
    if p.rc != 0 or not exe.is_file():
        return Result("smoke", name, "fail", f"build failed ({describe_rc(p)}):\n{text(p.err + p.out).strip()}")
    got = sh([str(exe)], ctx.timeout, cwd=wd)
    report = compare_runs(exp, got)
    return Result("smoke", name, "fail" if report else "pass", report)

@clean_test_workdir
def test_default_output(ctx: Ctx, path: Path) -> Result:
    """`canopy prog.py` with no -o builds ./prog in the working directory; an input without an extension is
    refused (the default name would be the source itself) and left untouched."""
    name = f"smoke/default-output {path.name} (canopy prog.py, no -o)"
    wd = workdir(ctx, "smoke", "default-output-" + path.name)
    work = wd / "cwd"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir()
    src = work / "prog.py"
    shutil.copy2(path, src)
    exp = run_cpython(ctx, src, wd)
    p = sh([str(ctx.canopy), "prog.py", "--cc", ctx.cc], 180, cwd=work)
    exe = work / "prog"
    if p.rc != 0 or not exe.is_file():
        return Result("smoke", name, "fail", f"canopy prog.py built no ./prog ({describe_rc(p)}):\n{text(p.err + p.out).strip()}")
    got = sh([str(exe)], ctx.timeout, cwd=work)
    report = compare_runs(exp, got)
    if report:
        return Result("smoke", name, "fail", report)
    bare = work / "noext"
    shutil.copy2(path, bare)
    before = bare.read_bytes()
    p = sh([str(ctx.canopy), "noext", "--cc", ctx.cc], 60, cwd=work)
    if p.rc == 0 or "-o" not in text(p.err):
        return Result("smoke", name, "fail", f"canopy noext must refuse and ask for -o, got {describe_rc(p)}:\n{text(p.err + p.out).strip()}")
    if bare.read_bytes() != before:
        return Result("smoke", name, "fail", "canopy noext modified the source file")
    return Result("smoke", name, "pass", "")


@clean_test_workdir
def test_smoke(ctx: Ctx, path: Path) -> Result:
    name = f"smoke/{path.name} (canopy file.py -o out)"
    wd = workdir(ctx, "smoke", path.name)
    exp = run_cpython(ctx, path, wd)
    exe = wd / "driver.bin"
    p = sh([str(ctx.canopy), str(path), "-o", str(exe), "--cc", ctx.cc], 180)
    if p.rc != 0 or not exe.is_file():
        return Result("smoke", name, "fail", f"driver build failed ({describe_rc(p)}):\n{text(p.err + p.out).strip()}")
    got = sh([str(exe)], ctx.timeout, cwd=wd)
    report = compare_runs(exp, got)
    return Result("smoke", name, "fail" if report else "pass", report)


@clean_test_workdir
def test_strip_and_no_strip(ctx: Ctx, path: Path) -> Result:
    """Default builds strip symbols; --no-strip keeps them; both match CPython."""
    name = f"smoke/strip-and-no-strip {path.name}"
    wd = workdir(ctx, "smoke", "strip-" + path.name)
    exp = run_cpython(ctx, path, wd)
    stripped = wd / "stripped.bin"
    unstripped = wd / "nostrip.bin"
    p1 = sh([str(ctx.canopy), str(path), "-o", str(stripped), "--cc", ctx.cc], 180)
    if p1.rc != 0 or not stripped.is_file():
        return Result("smoke", name, "fail", f"default stripped build failed ({describe_rc(p1)}):\n{text(p1.err + p1.out).strip()}")
    p2 = sh([str(ctx.canopy), str(path), "-o", str(unstripped), "--no-strip", "--cc", ctx.cc], 180)
    if p2.rc != 0 or not unstripped.is_file():
        return Result("smoke", name, "fail", f"--no-strip build failed ({describe_rc(p2)}):\n{text(p2.err + p2.out).strip()}")
    for label, exe in (("stripped", stripped), ("--no-strip", unstripped)):
        got = sh([str(exe)], ctx.timeout, cwd=wd)
        report = compare_runs(exp, got)
        if report:
            return Result("smoke", name, "fail", f"{label} run differed:\n{report}")
    if stripped.stat().st_size >= unstripped.stat().st_size:
        return Result("smoke", name, "fail", f"expected stripped ({stripped.stat().st_size} B) < --no-strip ({unstripped.stat().st_size} B)")
    if shutil.which("nm"):
        nm1 = sh(["nm", str(stripped)], 30)
        nm2 = sh(["nm", str(unstripped)], 30)
        c1 = len([l for l in text(nm1.out).splitlines() if l.strip()])
        c2 = len([l for l in text(nm2.out).splitlines() if l.strip()])
        if c1 >= c2:
            return Result("smoke", name, "fail", f"expected fewer symbols in stripped ({c1}) than --no-strip ({c2})")
    return Result("smoke", name, "pass", "")


@clean_test_workdir
def test_split_runtime_cache(ctx: Ctx, path: Path) -> Result:
    """Per-subsystem runtime cache compiles only active core VM TUs, skips unused native cores, and recompiles only 1 TU on 1-core edit."""
    name = f"smoke/split-runtime-cache {path.name}"
    wd = workdir(ctx, "smoke", "rtcache-" + path.name)
    exp = run_cpython(ctx, path, wd)
    cache = wd / "cache"
    cache.mkdir(exist_ok=True)
    rt_copy = wd / "rt"
    shutil.copytree(ctx.runtime, rt_copy)
    expected_units = len([
        f for f in rt_copy.glob("rt_*.c")
        if f.stem not in EXT_UNITS and f.stem != "rt_pybridge"
        and (not f.stem.startswith("rt_core_") or f.stem == "rt_core_genalias")
    ])
    exe = wd / "out.bin"
    cmd = ["env", f"CANOPY_CACHE_DIR={cache}", f"CANOPY_RUNTIME={rt_copy}", str(ctx.canopy), str(path), "-o", str(exe), "--cc", ctx.cc]
    # Cold build: compiles only the active core VM runtime TUs into cache (no unused rt_core_*.c).
    p1 = sh(cmd, 180)
    if p1.rc != 0 or not exe.is_file():
        return Result("smoke", name, "fail", f"cold build failed ({describe_rc(p1)}):\n{text(p1.err + p1.out).strip()}")
    rt_cold = {f.name for f in cache.glob("rt-*.o")}
    if len(rt_cold) != expected_units:
        return Result("smoke", name, "fail", f"expected {expected_units} rt-*.o cache entries after cold build, got {len(rt_cold)}")
    report = compare_runs(exp, sh([str(exe)], ctx.timeout, cwd=wd))
    if report:
        return Result("smoke", name, "fail", f"cold run differed:\n{report}")
    # Warm build: must reuse every cached runtime object with zero new rt-*.o files.
    p2 = sh(cmd, 180)
    if p2.rc != 0:
        return Result("smoke", name, "fail", f"warm build failed ({describe_rc(p2)}):\n{text(p2.err + p2.out).strip()}")
    rt_warm = {f.name for f in cache.glob("rt-*.o")}
    if rt_warm != rt_cold:
        return Result("smoke", name, "fail", f"warm build changed rt cache entries: {len(rt_warm - rt_cold)} added")
    # Edit an unused native core subsystem: must produce 0 new rt-*.o entries.
    unused_inc = rt_copy / "rt_core_random.inc"
    unused_inc.write_text(unused_inc.read_text(encoding="utf-8") + "\n/* unused core edit */\n", encoding="utf-8")
    p_unused = sh(cmd, 180)
    if p_unused.rc != 0:
        return Result("smoke", name, "fail", f"unused-core rebuild failed ({describe_rc(p_unused)}):\n{text(p_unused.err + p_unused.out).strip()}")
    rt_after_unused = {f.name for f in cache.glob("rt-*.o")}
    if rt_after_unused != rt_cold:
        return Result("smoke", name, "fail", f"editing unused rt_core_random.inc added {len(rt_after_unused - rt_cold)} rt-*.o entries")
    # Edit one active core VM subsystem and rebuild: only that one TU should produce a new rt-*.o entry.
    target_inc = rt_copy / "rt_math.inc"
    target_inc.write_text(target_inc.read_text(encoding="utf-8") + "\n/* incremental cache test */\n", encoding="utf-8")
    p3 = sh(cmd, 180)
    if p3.rc != 0:
        return Result("smoke", name, "fail", f"incremental rebuild failed ({describe_rc(p3)}):\n{text(p3.err + p3.out).strip()}")
    rt_inc = {f.name for f in cache.glob("rt-*.o")}
    added = rt_inc - rt_cold
    if len(added) != 1:
        return Result("smoke", name, "fail", f"expected exactly 1 new rt-*.o after editing rt_math.inc, got {len(added)}")
    report = compare_runs(exp, sh([str(exe)], ctx.timeout, cwd=wd))
    return Result("smoke", name, "fail" if report else "pass", report)


@clean_test_workdir
def test_opt_tiers_and_cache(ctx: Ctx) -> Result:
    """Tiered -O2/-Oz default, --size, --O2, hidden visibility, and per-mode cache isolation."""
    name = "smoke/opt-tiers-and-cache"
    wd = workdir(ctx, "smoke", "opt-tiers-cache")
    cache = wd / "cache"
    cache.mkdir(exist_ok=True)
    tp_dir = wd / "tp"
    tp_dir.mkdir(exist_ok=True)
    (wd / "uhelper.py").write_text("def mul_add(a: int, b: int) -> int:\n    return a * 3 + b\n", encoding="utf-8")
    (tp_dir / "tpmod.py").write_text("def tp_val(x: int) -> int:\n    return x * 5 + 1\n", encoding="utf-8")
    main_py = wd / "main.py"
    main_py.write_text(
        "import random\n"
        "import uhelper\n"
        "import tpmod\n"
        "random.seed(11)\n"
        "print(uhelper.mul_add(7, 2), tpmod.tp_val(4), random.randint(1, 100))\n",
        encoding="utf-8",
    )
    exp = sh(["env", f"PYTHONPATH={tp_dir}", ctx.python, str(main_py)], ctx.timeout, cwd=wd)
    if exp.rc != 0:
        return Result("smoke", name, "fail", f"CPython oracle failed: {text(exp.err)}")

    cc_log = wd / "cc.log"
    cc_wrap = wd / "log_cc.sh"
    cc_wrap.write_text(
        "#!/bin/sh\n"
        f"echo \"CALL: $*\" >> {shlex.quote(str(cc_log))}\n"
        f"exec {shlex.quote(ctx.cc)} \"$@\"\n",
        encoding="utf-8",
    )
    cc_wrap.chmod(0o755)

    def build_mode(tag: str, extra: list[str]) -> tuple[Path | None, str, str]:
        cc_log.write_text("", encoding="utf-8")
        exe = wd / f"out_{tag}.bin"
        cmd = [
            "env", "-u", "PYTHONPATH", "-u", "VIRTUAL_ENV",
            "CANOPY_SPLIT_STRICT=1",
            f"CANOPY_CACHE_DIR={cache}",
            str(ctx.canopy), str(main_py), "--path", str(tp_dir),
            "-o", str(exe), "--cc", str(cc_wrap), "--progress",
            *extra,
        ]
        p = sh(cmd, 180, cwd=wd)
        if p.rc != 0 or not exe.is_file():
            return None, "", f"{tag} build failed ({describe_rc(p)}):\n{text(p.err + p.out).strip()}"
        got = sh([str(exe)], ctx.timeout, cwd=wd)
        rep = compare_runs(exp, got)
        if rep:
            return None, "", f"{tag} output differed:\n{rep}"
        return exe, cc_log.read_text(encoding="utf-8") + "\n" + text(p.err), ""

    # 1. Default tiered build (cold)
    exe_tier, log_tier, err = build_mode("tiered", [])
    if err or exe_tier is None:
        return Result("smoke", name, "fail", err)
    tier_tu_cache = {f.name for f in cache.glob("tu-*.o")}
    tier_rt_cache = {f.name for f in cache.glob("rt-*.o")}
    calls_tier = [l for l in log_tier.splitlines() if l.startswith("CALL: ") and " -c " in l and "canopy-cccap-" not in l]
    rt_base_calls = [l for l in calls_tier if "/rt_base.c " in l]
    rt_cold_calls = [l for l in calls_tier if "/rt_unicode.c " in l]
    tu_calls_tier = [l for l in calls_tier if "/tu" in l and ".c " in l]
    main_tu_calls = [l for l in tu_calls_tier if " -O2 " in l and "-fvisibility=hidden" not in l]
    if len(main_tu_calls) != 1:
        return Result("smoke", name, "fail", f"expected exactly 1 main TU at -O2 without -fvisibility=hidden, got {len(main_tu_calls)}: {main_tu_calls}")
    if not rt_base_calls or " -O2 " not in rt_base_calls[0] or "-fvisibility=hidden" not in rt_base_calls[0]:
        return Result("smoke", name, "fail", f"expected rt_base.c at -O2 -fvisibility=hidden, got: {rt_base_calls}")
    if not rt_cold_calls or (" -Oz " not in rt_cold_calls[0] and " -Os " not in rt_cold_calls[0]) or "-fvisibility=hidden" not in rt_cold_calls[0]:
        return Result("smoke", name, "fail", f"expected rt_unicode.c at -Oz/-Os -fvisibility=hidden, got: {rt_cold_calls}")
    has_o2_tu = any(" -O2 " in l and "-fvisibility=hidden" in l for l in tu_calls_tier)
    has_size_tu = any((" -Oz " in l or " -Os " in l) and "-fvisibility=hidden" in l for l in tu_calls_tier)
    if not (has_o2_tu and has_size_tu):
        return Result("smoke", name, "fail", f"expected both -O2 (user helper) and -Oz/-Os (stdlib/third-party) hidden split TUs; saw {len(tu_calls_tier)} calls")

    # 2. --size build: must compile for size and isolate cache keys from tiered
    _, log_size, err = build_mode("size", ["--size"])
    if err:
        return Result("smoke", name, "fail", err)
    calls_size = [l for l in log_size.splitlines() if l.startswith("CALL: ") and " -c " in l and "canopy-cccap-" not in l]
    if not calls_size or any(" -O2 " in l for l in calls_size):
        return Result("smoke", name, "fail", f"expected --size to compile all missed TUs at -Oz/-Os, got: {calls_size[:5]}")
    after_size_tu = {f.name for f in cache.glob("tu-*.o")}
    after_size_rt = {f.name for f in cache.glob("rt-*.o")}
    if len(after_size_tu) <= len(tier_tu_cache) or len(after_size_rt) <= len(tier_rt_cache):
        return Result("smoke", name, "fail", "expected --size to create distinct tu-*.o and rt-*.o cache entries")

    # 3. --O2 build: must compile missed TUs at -O2 and isolate cache keys
    _, log_o2, err = build_mode("o2", ["--O2"])
    if err:
        return Result("smoke", name, "fail", err)
    calls_o2 = [l for l in log_o2.splitlines() if l.startswith("CALL: ") and " -c " in l and "canopy-cccap-" not in l]
    if not calls_o2 or any(" -Oz " in l or " -Os " in l for l in calls_o2):
        return Result("smoke", name, "fail", f"expected --O2 to compile all missed TUs at -O2, got: {calls_o2[:5]}")

    # 4. Warm default tiered build after --size and --O2: 100% cache hit (0 compiles)
    _, log_warm, err = build_mode("tiered_warm", [])
    if err:
        return Result("smoke", name, "fail", err)
    warm_compiles = [l for l in log_warm.splitlines() if l.startswith("CALL: ") and " -c " in l and "canopy-cccap-" not in l]
    if warm_compiles:
        return Result("smoke", name, "fail", f"expected 0 compiles on warm tiered rebuild after --size/--O2, got {len(warm_compiles)}: {warm_compiles[:3]}")

    # 5. On macOS, verify LC_DYLD_EXPORTS_TRIE stays tiny (hidden visibility + _main export)
    if sys.platform == "darwin" and shutil.which("otool"):
        ot = sh(["otool", "-l", str(exe_tier)], 30)
        lines = text(ot.out).splitlines()
        for idx, line in enumerate(lines):
            if "LC_DYLD_EXPORTS_TRIE" in line:
                for sub in lines[idx:idx + 5]:
                    if "datasize" in sub:
                        sz = int(sub.split()[-1])
                        if sz > 4096:
                            return Result("smoke", name, "fail", f"expected tiny LC_DYLD_EXPORTS_TRIE, got {sz} bytes")
                break
    return Result("smoke", name, "pass", "")


@clean_test_workdir
def test_post_prune_dead_cores(ctx: Ctx) -> Result:
    """Post-prune dead native cores & dead modules are omitted from emitted C and linked dylibs; live ones stay linked."""
    name = "smoke/post-prune-dead-cores"
    wd = workdir(ctx, "smoke", "post-prune-dead-cores")

    dead_cases = [
        ("dyn", HERE / "dynamic" / "prune_dead_native_cores.py"),
        ("multi", HERE / "multi" / "prune_dead_mod_and_cores" / "main.py"),
    ]
    forbidden_regs = [
        "rt_reg_mod_unicodedata",
        "rt_reg_mod__eval",
        "rt_reg_mod__lzma",
        "rt_reg_mod__bz2",
        "rt_reg_mod_zlib",
        "rt_reg_mod__sqlite3",
        "compress_and_norm",
        "run_eval",
        '{ "dead_heavy",',
        '{ "lzma",',
    ]
    for tag, src in dead_cases:
        c1 = wd / f"{tag}_1.c"
        c2 = wd / f"{tag}_2.c"
        exe = wd / f"{tag}.bin"
        for out_c in (c1, c2):
            p = sh([str(ctx.canopy), str(src), "--emit-c", str(out_c), "--no-progress"], 120)
            if p.rc != 0 or not out_c.is_file():
                return Result("smoke", name, "fail", f"{tag} --emit-c failed:\n{text(p.err + p.out).strip()}")
        t1 = c1.read_text(encoding="utf-8")
        t2 = c2.read_text(encoding="utf-8")
        if t1 != t2:
            return Result("smoke", name, "fail", f"{tag} emitted C is not byte-for-byte deterministic")
        if "#define RT_SINGLE_THREADED 1" not in t1:
            return Result("smoke", name, "fail", f"{tag} missing RT_SINGLE_THREADED 1 after pruning eval/thread")
        for sym in forbidden_regs:
            if sym in t1:
                return Result("smoke", name, "fail", f"{tag} emitted C unexpectedly references pruned symbol {sym}")
        pb = sh([str(ctx.canopy), str(src), "-o", str(exe), "--cc", ctx.cc, "--no-progress"], 180)
        if pb.rc != 0 or not exe.is_file():
            return Result("smoke", name, "fail", f"{tag} build failed:\n{text(pb.err + pb.out).strip()}")
        rep = compare_runs(run_cpython(ctx, src, wd), sh([str(exe)], ctx.timeout, cwd=wd))
        if rep:
            return Result("smoke", name, "fail", f"{tag} output differed:\n{rep}")
        ld_cmd = ["otool", "-L", str(exe)] if sys.platform == "darwin" else ["ldd", str(exe)]
        ld_p = sh(ld_cmd, 30)
        ld_out = text(ld_p.out)
        for bad_lib in ("liblzma", "libbz2", "libz.", "libsqlite3"):
            if bad_lib in ld_out:
                return Result("smoke", name, "fail", f"{tag} binary unexpectedly linked {bad_lib}:\n{ld_out}")

    live_src = HERE / "dynamic" / "prune_live_native_cores.py"
    live_c = wd / "live.c"
    live_exe = wd / "live.bin"
    p_lc = sh([str(ctx.canopy), str(live_src), "--emit-c", str(live_c), "--no-progress"], 120)
    if p_lc.rc != 0 or not live_c.is_file():
        return Result("smoke", name, "fail", f"live --emit-c failed:\n{text(p_lc.err + p_lc.out).strip()}")
    lt = live_c.read_text(encoding="utf-8")
    for req in ("rt_reg_mod_unicodedata();", "rt_reg_mod__eval();", "rt_reg_mod__lzma();"):
        if req not in lt:
            return Result("smoke", name, "fail", f"live emitted C missing required registration {req}")
    p_lb = sh([str(ctx.canopy), str(live_src), "-o", str(live_exe), "--cc", ctx.cc, "--no-progress"], 180)
    if p_lb.rc != 0 or not live_exe.is_file():
        return Result("smoke", name, "fail", f"live build failed:\n{text(p_lb.err + p_lb.out).strip()}")
    rep = compare_runs(run_cpython(ctx, live_src, wd), sh([str(live_exe)], ctx.timeout, cwd=wd))
    return Result("smoke", name, "fail" if rep else "pass", rep)


@clean_test_workdir
def test_cc_flag_fallbacks(ctx: Ctx) -> Result:
    """Compiler wrappers rejecting -Oz (or -Oz/-Os/-fvisibility=hidden) cleanly fall back to -Os / -O2."""
    name = "smoke/cc-flag-fallbacks"
    wd = workdir(ctx, "smoke", "cc-flag-fallbacks")
    src = wd / "prog.py"
    src.write_text("import random\nrandom.seed(3)\nprint(random.randint(1, 50))\n", encoding="utf-8")
    exp = run_cpython(ctx, src, wd)

    for case_name, reject, expect_flag, forbid_flag in [
        ("no_oz_fallback_os", ("-Oz",), "-Os", "-Oz"),
        ("no_size_no_vis_fallback_o2", ("-Oz", "-Os", "-fvisibility=hidden"), "-O2", "-fvisibility=hidden"),
    ]:
        case_dir = wd / case_name
        case_dir.mkdir(exist_ok=True)
        cache = case_dir / "cache"
        cache.mkdir(exist_ok=True)
        log_file = case_dir / "cc.log"
        wrap = case_dir / "cc_wrap.sh"
        rej_cases = "|".join(shlex.quote(r) for r in reject)
        wrap.write_text(
            "#!/bin/sh\n"
            f"echo \"CALL: $*\" >> {shlex.quote(str(log_file))}\n"
            "for a in \"$@\"; do\n"
            f"  case \"$a\" in {rej_cases}) echo \"error: unsupported option $a\" >&2; exit 1 ;; esac\n"
            "done\n"
            f"exec {shlex.quote(ctx.cc)} \"$@\"\n",
            encoding="utf-8",
        )
        wrap.chmod(0o755)
        exe = case_dir / "out.bin"
        p = sh(
            ["env", "CANOPY_SPLIT_STRICT=1", f"CANOPY_CACHE_DIR={cache}",
             str(ctx.canopy), str(src), "--size", "-o", str(exe), "--cc", str(wrap)],
            180, cwd=case_dir,
        )
        if p.rc != 0 or not exe.is_file():
            return Result("smoke", name, "fail", f"{case_name} build failed ({describe_rc(p)}):\n{text(p.err + p.out).strip()}")
        rep = compare_runs(exp, sh([str(exe)], ctx.timeout, cwd=case_dir))
        if rep:
            return Result("smoke", name, "fail", f"{case_name} output differed:\n{rep}")
        calls = [l for l in log_file.read_text(encoding="utf-8").splitlines()
                 if l.startswith("CALL: ") and " -c " in l and "canopy-cccap-" not in l]
        if not calls:
            return Result("smoke", name, "fail", f"{case_name}: no compile calls logged")
        if not any(f" {expect_flag} " in l for l in calls):
            return Result("smoke", name, "fail", f"{case_name}: expected fallback flag {expect_flag}, got: {calls[:3]}")
        if any(f" {forbid_flag} " in l for l in calls):
            return Result("smoke", name, "fail", f"{case_name}: forbidden flag {forbid_flag} used in compile call")
    return Result("smoke", name, "pass", "")


@clean_test_workdir
def test_strip_docstrings(ctx: Ctx) -> Result:
    """-OO and --strip-docstrings strip docstrings to None matching python3 -OO and omit them from emitted C."""
    name = "smoke/strip-docstrings"
    wd = workdir(ctx, "smoke", "strip-docstrings")
    (wd / "doc_mod.py").write_text(
        '"""MODULE DOC UNIQUE MARKER 12345"""\n'
        'def helper(x: int) -> int:\n'
        '    """HELPER DOC UNIQUE MARKER 22222"""\n'
        '    return x + 1\n'
        '\n'
        'def get_mod_doc() -> object:\n'
        '    return __doc__\n',
        encoding="utf-8",
    )
    prog = wd / "prog.py"
    prog.write_text(
        '"""MAIN DOC UNIQUE MARKER 67890"""\n'
        'import doc_mod\n'
        '\n'
        'def make_classes() -> tuple[object, object, object]:\n'
        '    class RtDoc:\n'
        '        """CLASS DOC UNIQUE MARKER 99999"""\n'
        '        x = 1\n'
        '        def m(self) -> int:\n'
        '            """METHOD DOC UNIQUE MARKER 88888"""\n'
        '            return self.x\n'
        '    class ExplicitDoc:\n'
        '        __doc__ = "explicit custom doc"\n'
        '    return (RtDoc.__doc__, RtDoc.__dict__.get("__doc__"), ExplicitDoc.__doc__)\n'
        '\n'
        'print("main_globals_doc:", repr(globals()["__doc__"]))\n'
        'print("mod_doc:", repr(doc_mod.__doc__))\n'
        'print("mod_get_doc:", repr(doc_mod.get_mod_doc()))\n'
        'print("classes:", repr(make_classes()))\n'
        'print("helper:", doc_mod.helper(41))\n',
        encoding="utf-8",
    )

    py_def = run_cpython(ctx, prog, wd)
    py_oo = sh([ctx.python, "-OO", str(prog)], ctx.timeout, cwd=wd)
    if py_oo.rc != 0:
        return Result("smoke", name, "fail", f"python3 -OO failed: {text(py_oo.err + py_oo.out).strip()}")

    for tag, flags, exp in [
        ("default", [], py_def),
        ("dash_OO", ["-OO"], py_oo),
        ("long_flag", ["--strip-docstrings"], py_oo),
    ]:
        exe = wd / f"prog_{tag}"
        b = sh([str(ctx.canopy), *flags, str(prog), "-o", str(exe)], ctx.timeout, cwd=wd)
        if b.rc != 0 or not exe.is_file():
            return Result("smoke", name, "fail", f"{tag} build failed ({describe_rc(b)}):\n{text(b.err + b.out).strip()}")
        rep = compare_runs(exp, sh([str(exe)], ctx.timeout, cwd=wd))
        if rep:
            return Result("smoke", name, "fail", f"{tag} output differed:\n{rep}")

    c_def_path = wd / "def.c"
    c_oo_path = wd / "oo.c"
    c_def = sh([str(ctx.canopy), str(prog), "--emit-c", str(c_def_path)], ctx.timeout, cwd=wd)
    c_oo = sh([str(ctx.canopy), "-OO", str(prog), "--emit-c", str(c_oo_path)], ctx.timeout, cwd=wd)
    if c_def.rc != 0 or c_oo.rc != 0 or not c_def_path.is_file() or not c_oo_path.is_file():
        return Result("smoke", name, "fail", f"--emit-c failed: def={c_def.rc} oo={c_oo.rc}")
    s_def = c_def_path.read_text(encoding="utf-8")
    s_oo = c_oo_path.read_text(encoding="utf-8")
    for marker in ("MAIN DOC UNIQUE MARKER 67890", "MODULE DOC UNIQUE MARKER 12345", "CLASS DOC UNIQUE MARKER 99999"):
        if marker not in s_def:
            return Result("smoke", name, "fail", f"expected default --emit-c to retain {marker!r}")
        if marker in s_oo:
            return Result("smoke", name, "fail", f"expected -OO --emit-c to strip {marker!r}")
    for unused_marker in ("HELPER DOC UNIQUE MARKER 22222", "METHOD DOC UNIQUE MARKER 88888"):
        if unused_marker in s_oo:
            return Result("smoke", name, "fail", f"expected -OO --emit-c to strip {unused_marker!r}")
    return Result("smoke", name, "pass", "")


def _write_ext_probe_cc_wrapper(
    wd: Path,
    cc: str,
    name: str,
    log_file: Path,
    *,
    reject_tokens: tuple[str, ...] = (),
    fail_on_build_tokens: tuple[str, ...] = (),
) -> Path:
    wrapper = wd / name
    rej = " ".join(shlex.quote(t) for t in reject_tokens)
    bld = " ".join(shlex.quote(t) for t in fail_on_build_tokens)
    cc_q = shlex.quote(cc)
    log_q = shlex.quote(str(log_file))
    script = f"""#!/bin/sh
echo "CC_CALL: $*" >> {log_q}
IS_PROBE=0
for a in "$@"; do
    case "$a" in
        *canopy-probe-*/probe.c) IS_PROBE=1 ;;
    esac
done
for tok in {rej}; do
    for a in "$@"; do
        case "$a" in
            *"$tok"*)
                echo "ld: library not found for $tok" >&2
                exit 1
                ;;
        esac
    done
    if [ "$IS_PROBE" = "1" ]; then
        for a in "$@"; do
            if [ -f "$a" ] && grep -q "$tok" "$a" 2>/dev/null; then
                echo "probe.c:1:10: fatal error: '$tok' file not found" >&2
                exit 1
            fi
        done
    fi
done
if [ "$IS_PROBE" = "0" ]; then
    for tok in {bld}; do
        for a in "$@"; do
            case "$a" in
                *"$tok"*)
                    echo "ld: library not found for $tok" >&2
                    exit 1
                    ;;
            esac
        done
    done
fi
exec {cc_q} "$@"
"""
    wrapper.write_text(script, encoding="utf-8")
    wrapper.chmod(0o755)
    return wrapper


@clean_test_workdir
def test_ext_lib_probe_missing_unguarded(ctx: Ctx) -> Result:
    """Unguarded import of an EXT_RT_UNITS core fails fast with an actionable Canopy error when its C library is absent."""
    name = "smoke/ext-lib-probe-missing-unguarded"
    wd = workdir(ctx, "smoke", "ext-probe-unguarded")
    cache = wd / "cache"
    cache.mkdir(exist_ok=True)
    cc_log = wd / "cc.log"
    wrapper = _write_ext_probe_cc_wrapper(
        wd, ctx.cc, "cc_reject", cc_log,
        reject_tokens=("sqlite3.h", "-lsqlite3", "lzma.h", "-llzma"),
    )
    # Case 1: unguarded `import sqlite3` via --emit-c fails before C emission
    sq_py = wd / "unguarded_sqlite.py"
    sq_py.write_text("import sqlite3\nprint(sqlite3.paramstyle)\n", encoding="utf-8")
    out_c = wd / "out.c"
    p1 = sh(["env", f"CANOPY_CACHE_DIR={cache}", str(ctx.canopy), str(sq_py), "--emit-c", str(out_c), "--cc", str(wrapper)], 60, cwd=wd)
    err1 = text(p1.err + p1.out).strip()
    if p1.rc != 1 or out_c.exists():
        return Result("smoke", name, "fail", f"unguarded sqlite3: expected exit 1 and no C output, got {describe_rc(p1)}:\n{err1}")
    for sub in ("_sqlite3", "sqlite3.h", "-lsqlite3", "PKG_CONFIG_PATH"):
        if sub not in err1:
            return Result("smoke", name, "fail", f"unguarded sqlite3: expected {sub!r} in error:\n{err1}")
    # Case 2: unguarded `import _lzma` via full build fails fast without split retries
    lz_py = wd / "unguarded_lzma.py"
    lz_py.write_text("import _lzma\nprint(_lzma.CHECK_CRC64)\n", encoding="utf-8")
    lz_bin = wd / "lz.bin"
    p2 = sh(["env", f"CANOPY_CACHE_DIR={cache}", str(ctx.canopy), str(lz_py), "-o", str(lz_bin), "--cc", str(wrapper), "--progress"], 60, cwd=wd)
    err2 = text(p2.err + p2.out).strip()
    if p2.rc != 1 or lz_bin.exists():
        return Result("smoke", name, "fail", f"unguarded _lzma: expected exit 1 and no binary, got {describe_rc(p2)}:\n{err2}")
    for sub in ("_lzma", "liblzma", "lzma.h", "-llzma", "xz", "PKG_CONFIG_PATH"):
        if sub not in err2:
            return Result("smoke", name, "fail", f"unguarded _lzma: expected {sub!r} in error:\n{err2}")
    for bad in ("compiling the program as one C file", "compiling the modules again"):
        if bad in err2:
            return Result("smoke", name, "fail", f"unguarded _lzma unexpectedly retried C build ({bad!r}):\n{err2}")
    return Result("smoke", name, "pass")


@clean_test_workdir
def test_ext_lib_probe_missing_guarded(ctx: Ctx) -> Result:
    """Guarded try/except ImportError takes the fallback and emits a canopy: note: when an external C library is absent."""
    name = "smoke/ext-lib-probe-missing-guarded"
    wd = workdir(ctx, "smoke", "ext-probe-guarded")
    cache = wd / "cache"
    cache.mkdir(exist_ok=True)
    cc_log = wd / "cc.log"
    wrapper = _write_ext_probe_cc_wrapper(
        wd, ctx.cc, "cc_reject", cc_log,
        reject_tokens=("sqlite3.h", "-lsqlite3", "lzma.h", "-llzma"),
    )
    cases = [
        (
            "user_sqlite3",
            "try:\n    import sqlite3\n    c = sqlite3.connect(':memory:')\n    mode = 'present'\nexcept ImportError as e:\n    mode = 'missing:' + type(e).__name__\nprint(mode)\n",
            "_sqlite3",
            "sqlite3.h",
            "missing:ModuleNotFoundError\n",
        ),
        (
            "user_lzma_direct",
            "try:\n    import _lzma\n    mode = 'present'\nexcept ImportError as e:\n    mode = 'missing:' + type(e).__name__\nprint(mode)\n",
            "_lzma",
            "lzma.h",
            "missing:ModuleNotFoundError\n",
        ),
        (
            "lib_shutil_lzma",
            "import shutil\nfmts = [n for n, _ in shutil.get_archive_formats()]\nprint('zip' in fmts, 'xztar' in fmts)\n",
            "_lzma",
            "lzma.h",
            "True False\n",
        ),
    ]
    for tag, src, mod_sub, hdr_sub, expected_out in cases:
        py = wd / f"{tag}.py"
        py.write_text(src, encoding="utf-8")
        exe = wd / f"{tag}.bin"
        p = sh(["env", f"CANOPY_CACHE_DIR={cache}", str(ctx.canopy), str(py), "-o", str(exe), "--cc", str(wrapper)], 180, cwd=wd)
        err = text(p.err + p.out).strip()
        if p.rc != 0 or not exe.is_file():
            return Result("smoke", name, "fail", f"case {tag}: build failed ({describe_rc(p)}):\n{err}")
        if "canopy: note:" not in err or mod_sub not in err or hdr_sub not in err:
            return Result("smoke", name, "fail", f"case {tag}: expected canopy: note naming {mod_sub!r} and {hdr_sub!r}:\n{err}")
        got = sh([str(exe)], ctx.timeout, cwd=wd)
        if got.rc != 0 or text(got.out) != expected_out:
            return Result("smoke", name, "fail", f"case {tag}: expected stdout {expected_out!r}, got {describe_rc(got)} stdout={text(got.out)!r} stderr={text(got.err)!r}")
    return Result("smoke", name, "pass")


@clean_test_workdir
def test_ext_lib_probe_cache_and_zero_cost(ctx: Ctx) -> Result:
    """print(1) triggers zero probes; present external cores probe once on cold build, cache on disk, skip probing on warm build, and match python3."""
    name = "smoke/ext-lib-probe-cache-and-zero-cost"
    wd = workdir(ctx, "smoke", "ext-probe-cache")
    cache = wd / "cache"
    cache.mkdir(exist_ok=True)
    cc_log = wd / "cc.log"
    wrapper = _write_ext_probe_cc_wrapper(wd, ctx.cc, "cc_log", cc_log)
    # 1. Zero cost for print(1): no probe calls and no ext-*.probe files
    p1_py = wd / "p1.py"
    p1_py.write_text("print(1)\n", encoding="utf-8")
    p1_bin = wd / "p1.bin"
    r0 = sh(["env", f"CANOPY_CACHE_DIR={cache}", str(ctx.canopy), str(p1_py), "-o", str(p1_bin), "--cc", str(wrapper)], 180, cwd=wd)
    if r0.rc != 0 or not p1_bin.is_file():
        return Result("smoke", name, "fail", f"print(1) build failed ({describe_rc(r0)}):\n{text(r0.err + r0.out).strip()}")
    p1_probes = [ln for ln in cc_log.read_text(encoding="utf-8").splitlines() if "canopy-probe-" in ln]
    if p1_probes or list(cache.glob("ext-*.probe")):
        return Result("smoke", name, "fail", f"print(1) unexpectedly probed external libraries: calls={p1_probes} files={list(cache.glob('ext-*.probe'))}")
    rep0 = compare_runs(run_cpython(ctx, p1_py, wd), sh([str(p1_bin)], ctx.timeout, cwd=wd))
    if rep0:
        return Result("smoke", name, "fail", f"print(1) run differed:\n{rep0}")
    # 2. Cold build of _sqlite3 probes once and stores ext-*.probe; warm build skips probe completely
    sq_py = wd / "use_sqlite.py"
    sq_py.write_text("import _sqlite3\nc = _sqlite3.connect(':memory:')\nprint(c.execute('select 6*7').fetchone())\n", encoding="utf-8")
    sq_bin = wd / "sq.bin"
    exp = run_cpython(ctx, sq_py, wd)
    cc_log.write_text("", encoding="utf-8")
    r1 = sh(["env", f"CANOPY_CACHE_DIR={cache}", str(ctx.canopy), str(sq_py), "-o", str(sq_bin), "--cc", str(wrapper)], 180, cwd=wd)
    if r1.rc != 0 or not sq_bin.is_file():
        return Result("smoke", name, "fail", f"cold _sqlite3 build failed ({describe_rc(r1)}):\n{text(r1.err + r1.out).strip()}")
    cold_probes = [ln for ln in cc_log.read_text(encoding="utf-8").splitlines() if "canopy-probe-" in ln]
    if len(cold_probes) != 1:
        return Result("smoke", name, "fail", f"expected 1 cold probe call for _sqlite3, got {len(cold_probes)}: {cold_probes}")
    if len(list(cache.glob("ext-*.probe"))) != 1:
        return Result("smoke", name, "fail", f"expected 1 cached ext-*.probe file, got {list(cache.glob('ext-*.probe'))}")
    rep1 = compare_runs(exp, sh([str(sq_bin)], ctx.timeout, cwd=wd))
    if rep1:
        return Result("smoke", name, "fail", f"cold _sqlite3 run differed:\n{rep1}")
    cc_log.write_text("", encoding="utf-8")
    r2 = sh(["env", f"CANOPY_CACHE_DIR={cache}", str(ctx.canopy), str(sq_py), "-o", str(sq_bin), "--cc", str(wrapper)], 180, cwd=wd)
    if r2.rc != 0 or not sq_bin.is_file():
        return Result("smoke", name, "fail", f"warm _sqlite3 build failed ({describe_rc(r2)}):\n{text(r2.err + r2.out).strip()}")
    warm_probes = [ln for ln in cc_log.read_text(encoding="utf-8").splitlines() if "canopy-probe-" in ln]
    if len(warm_probes) != 0:
        return Result("smoke", name, "fail", f"warm build should skip probe (expected 0 calls, got {len(warm_probes)}): {warm_probes}")
    rep2 = compare_runs(exp, sh([str(sq_bin)], ctx.timeout, cwd=wd))
    return Result("smoke", name, "fail" if rep2 else "pass", rep2)


@clean_test_workdir
def test_ext_lib_probe_non_retryable_build_err(ctx: Ctx) -> Result:
    """Post-probe external C compile/link failures are non-retryable (no split retry or monolithic fallback) and invalidate stale probe cache."""
    name = "smoke/ext-lib-probe-non-retryable-build-err"
    wd = workdir(ctx, "smoke", "ext-probe-non-retry")
    sq_py = wd / "use_sqlite.py"
    sq_py.write_text("import _sqlite3\nc = _sqlite3.connect(':memory:')\nprint(c.execute('select 1').fetchone())\n", encoding="utf-8")
    for tag, fail_tok, phase in (
        ("link_fail", "-lsqlite3", "link"),
        ("compile_fail", "rt_core_sqlite3.c", "compile"),
    ):
        cache = wd / f"cache_{tag}"
        cache.mkdir(exist_ok=True)
        cc_log = wd / f"cc_{tag}.log"
        wrapper = _write_ext_probe_cc_wrapper(
            wd, ctx.cc, f"cc_{tag}", cc_log,
            fail_on_build_tokens=(fail_tok,),
        )
        exe = wd / f"{tag}.bin"
        p = sh(["env", f"CANOPY_CACHE_DIR={cache}", str(ctx.canopy), str(sq_py), "-o", str(exe), "--cc", str(wrapper), "--progress"], 180, cwd=wd)
        err = text(p.err + p.out).strip()
        if p.rc != 1 or exe.is_file():
            return Result("smoke", name, "fail", f"case {tag}: expected exit 1 and no binary, got {describe_rc(p)}:\n{err}")
        for sub in ("external C library 'sqlite3'", f"failed to {phase}", "PKG_CONFIG_PATH"):
            if sub not in err:
                return Result("smoke", name, "fail", f"case {tag}: expected {sub!r} in error:\n{err}")
        for bad in ("compiling the program as one C file", "compiling the modules again"):
            if bad in err:
                return Result("smoke", name, "fail", f"case {tag}: unexpectedly retried C build ({bad!r}):\n{err}")
        if list(cache.glob("ext-*.probe")):
            return Result("smoke", name, "fail", f"case {tag}: stale ext-*.probe file was not invalidated: {list(cache.glob('ext-*.probe'))}")
    return Result("smoke", name, "pass")


# -------------------------------------------------------------------- reject

def read_header(path: Path) -> str:
    with path.open(encoding="utf-8") as f:
        return f.readline().rstrip("\r\n")


def test_reject(ctx: Ctx, path: Path) -> Result:
    name = f"reject/{path.name}"
    m = EXPECT_ERROR.match(read_header(path))
    if not m or not m.group("sub"):
        return Result("reject", name, "fail", "first line must be `# expect-error: <substring>`")
    sub = m.group("sub")
    with test_workdir(ctx, "reject", path.name) as wd:
        nlines = len(path.read_text(encoding="utf-8").split("\n"))
        p = sh([str(ctx.canopy), str(path), "--emit-c", str(wd / "out.c")], ctx.timeout)
        shown = text(p.err + p.out).strip()
        if p.rc == 0:
            return Result("reject", name, "fail", f"compiler accepted the program (expected a compile error containing {sub!r})")
        if p.rc != 1:
            return Result("reject", name, "fail", f"expected exit 1, got {describe_rc(p)}:\n{shown}")
        errors = [mm for mm in ERROR_LINE.finditer(text(p.err + p.out))]
        if not errors:
            return Result("reject", name, "fail", f"exit 1 but no `file:line:col: error: message` line in the output:\n{shown}")
        for mm in errors:
            if sub in mm.group("msg") and Path(mm.group("file")).name == path.name \
                    and 1 <= int(mm.group("line")) <= nlines:
                return Result("reject", name, "pass")
        return Result("reject", name, "fail",
                      f"no error line for {path.name} (line 1..{nlines}) has a message containing {sub!r}.\n"
                      f"compiler output:\n{shown}")


# ----------------------------------------------------------- runtime errors

def parse_runtime_header(path: Path) -> tuple[int, list[str], list[str]]:
    exit_code, stdout, stderr = 0, [], []
    for line in path.read_text(encoding="utf-8").split("\n"):
        if not line.startswith("# expect-"):
            break
        key, _, val = line[2:].partition(":")
        val = val[1:] if val.startswith(" ") else val
        if key == "expect-exit":
            exit_code = int(val)
        elif key == "expect-stdout":
            stdout.append(val)
        elif key == "expect-stderr":
            stderr.append(val)
        else:
            raise ValueError(f"unknown header {key!r}")
    return exit_code, stdout, stderr


def test_runtime(ctx: Ctx, path: Path) -> Result:
    name = f"runtime/{path.name}"
    try:
        exit_code, out_lines, err_subs = parse_runtime_header(path)
    except ValueError as exc:
        return Result("runtime", name, "fail", f"bad header: {exc}")
    with test_workdir(ctx, "runtime", path.name) as wd:
        exe, err, _ = compile_with_canopy(ctx, path, wd)
        if exe is None:
            return Result("runtime", name, "fail", err)
        got = sh([str(exe)], ctx.timeout, cwd=wd)
        expected = Proc(exit_code, ("\n".join(out_lines) + "\n").encode() if out_lines else b"", b"")
        report = compare_runs(expected, got)
        stderr_text = text(got.err)
        for sub in err_subs:
            if sub not in stderr_text:
                report += ("\n" if report else "") + f"stderr does not contain {sub!r}; it was:\n{tail(got.err)}"
        return Result("runtime", name, "fail" if report else "pass", report)


# --------------------------------------------------------------------- mypy

def find_mypy(spec: str | None) -> list[str] | None:
    candidates: list[list[str]] = []
    if spec:
        candidates.append(shlex.split(spec))
    else:
        if shutil.which("mypy"):
            candidates.append(["mypy"])
        candidates.append([sys.executable, "-m", "mypy"])
    for cand in candidates:
        p = sh([*cand, "--version"], 60)
        if p.rc == 0 and b"mypy" in p.out:
            return cand
    return None


def run_mypy(cmd: list[str], files: list[Path], cache: Path) -> list[Result]:
    p = sh([*cmd, "--strict", "--no-color-output", "--no-error-summary", "--cache-dir", str(cache),
            *map(str, files)], 900, max_rss=6 << 30)
    output = text(p.out + p.err)
    if p.rc not in (0, 1):
        return [Result("mypy", f"mypy/{f.parent.name}/{f.name}", "fail", f"mypy crashed ({describe_rc(p)}):\n{output}")
                for f in files]
    per_file: dict[str, list[str]] = {}
    for line in output.splitlines():
        m = re.match(r"^(.*?):\d+(?::\d+)?: (error|note): ", line)
        if m:
            per_file.setdefault(str(Path(m.group(1)).resolve()), []).append(line)
    results = []
    for f in files:
        lines = per_file.get(str(f.resolve()), [])
        bad = any(": error: " in ln for ln in lines)
        results.append(Result("mypy", f"mypy/{f.parent.name}/{f.name}", "fail" if bad else "pass", "\n".join(lines)))
    return results


# ---------------------------------------------------------------- self-check

def self_check(args: argparse.Namespace) -> int:
    """Validate the test files with CPython alone; no compiler involved."""
    problems: list[str] = []
    run_files = sorted((HERE / "run").glob("*.py"))
    warn_files = sorted((HERE / "warnings").glob("*.py"))
    reject_files = sorted((HERE / "reject").glob("*.py"))
    rt_files = sorted((HERE / "runtime_errors").glob("*.py"))
    print(f"tests/run: {len(run_files)} programs (minimum {MIN_RUN})")
    print(f"tests/warnings: {len(warn_files)} programs")
    print(f"tests/reject: {len(reject_files)} programs (minimum {MIN_REJECT})")
    print(f"tests/runtime_errors: {len(rt_files)} programs")
    if len(run_files) < MIN_RUN:
        problems.append(f"only {len(run_files)} programs in tests/run")
    if len(reject_files) < MIN_REJECT:
        problems.append(f"only {len(reject_files)} programs in tests/reject")

    stop_event = threading.Event()
    lock = threading.Lock()
    with managed_work_dir(Path(tempfile.mkdtemp(prefix="canopy-selfcheck-")), keep=False, stop_event=stop_event) as work:
        ctx = Ctx(args, work, stop_event=stop_event)

        def check_run(path: Path, fails_on_purpose: bool) -> None:
            if ctx.stop_event.is_set():
                return
            p = run_cpython(ctx, path, ctx.work, read_args(path))
            msg = ""
            last = tail(p.err, 1)
            if p.rc is None:
                msg = "python3 timed out"
            elif fails_on_purpose and not (p.rc == 1 and re.match(r"^\w*Error\b", last)):
                msg = f"err*-named program must exit 1 with a ...Error on stderr; got {describe_rc(p)}: {last}"
            elif not fails_on_purpose and p.rc != 0:
                msg = f"python3 exited {p.rc}: {last}"
            first = path.read_text(encoding="utf-8").split("\n", 1)[0]
            if not first.startswith("#") or first.startswith("# expect"):
                msg = msg or "first line must be a descriptive comment (not `# expect...`)"
            if not path.read_bytes().endswith(b"\n"):
                msg = msg or "file does not end with a newline"
            if msg:
                with lock:
                    problems.append(f"{path.relative_to(ROOT)}: {msg}")

        ex = concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs))
        futs: list[concurrent.futures.Future[None]] = []
        try:
            futs = [ex.submit(check_run, f, f.name.startswith("err")) for f in run_files]
            for f in rt_files:
                futs.append(ex.submit(check_runtime_py, ctx, f, problems, lock))
            for fut in futs:
                fut.result()
        except BaseException:
            stop_event.set()
            ex.shutdown(wait=False, cancel_futures=True)
            pending = [f for f in futs if not f.done()]
            _, not_done = concurrent.futures.wait(pending, timeout=3.0) if pending else (set(), set())
            if not not_done:
                ex.shutdown(wait=True)
            raise
        else:
            ex.shutdown(wait=True)

        inline = write_inline_reject(ctx.work / "inline_reject")
        print(f"tests/reject inline (harness-written, not valid Python): {len(inline)} programs")
        for f in reject_files + inline:
            is_inline = f in inline
            label = f.name if is_inline else str(f.relative_to(ROOT))
            m = EXPECT_ERROR.match(read_header(f))
            if not m or not m.group("sub"):
                problems.append(f"{label}: first line is not `# expect-error: <substring>`")
            try:
                with py_warnings.catch_warnings():
                    py_warnings.simplefilter("ignore", SyntaxWarning)
                    compile(f.read_text(encoding="utf-8"), str(f), "exec")
                valid = True
            except (SyntaxError, MemoryError, RecursionError):  # CPython 3.15 refuses the 8000-deep chains with MemoryError("Parser stack overflowed")
                valid = False
            if is_inline and valid and not f.name.startswith("nest_over_"):  # chain_reject_programs(): valid Python that is too long to check in
                problems.append(f"{label}: inline reject case is valid Python; move it to tests/reject/")
            if not is_inline and not valid:
                problems.append(f"{label}: not valid Python; add it to INLINE_REJECT in run_tests.py")
        for f in rt_files:
            try:
                parse_runtime_header(f)
            except ValueError as exc:
                problems.append(f"{f.relative_to(ROOT)}: {exc}")

        lp = sh([sys.executable, str(HERE / "lexer_test.py"), "--self-check"], 300)
        sys.stdout.write(text(lp.out + lp.err))
        rc = lp.rc
        if rc != 0:
            problems.append("lexer self-check failed")

        mypy = find_mypy(args.mypy)
        if mypy is None:
            print("mypy: NOT AVAILABLE (type check skipped)")
            if args.require_mypy:
                problems.append("mypy required but not available")
        else:
            print(f"mypy: using `{' '.join(mypy)}`")
            if ctx.cache_root is not None:
                mk = hc.mypy_cache_key(mypy, ctx.python)
                with hc.try_exclusive_lock(ctx.cache_root / "mypy" / f"{mk}.lock") as locked:
                    if locked:
                        res = run_mypy(mypy, run_files + rt_files, ctx.cache_root / "mypy" / mk)
                    else:
                        mypy_cache = ctx.work / "mypy-cache"
                        try:
                            res = run_mypy(mypy, run_files + rt_files, mypy_cache)
                        finally:
                            shutil.rmtree(mypy_cache, ignore_errors=True)
            else:
                mypy_cache = ctx.work / "mypy-cache"
                try:
                    res = run_mypy(mypy, run_files + rt_files, mypy_cache)
                finally:
                    shutil.rmtree(mypy_cache, ignore_errors=True)
            bad = [r for r in res if r.status == "fail"]
            print(f"mypy --strict: {len(res) - len(bad)} clean, {len(bad)} with errors")
            problems.extend(f"{r.name}:\n{r.detail}" for r in bad)
    for pr in problems:
        print(f"PROBLEM {pr}")
    print(f"self-check: {'OK' if not problems else str(len(problems)) + ' problem(s)'}")
    return 1 if problems else 0


def check_runtime_py(ctx: Ctx, path: Path, problems: list[str], lock: threading.Lock) -> None:
    """runtime_errors programs are valid Python too and only differ from CPython at the
    overflow: the expected stdout must be exactly the first lines CPython prints."""
    if ctx.stop_event.is_set():
        return
    msg = ""
    try:
        exit_code, expected, _ = parse_runtime_header(path)
        p = run_cpython(ctx, path, ctx.work)
        if p.rc is None:
            msg = "python3 timed out"
        else:
            actual = text(p.out).split("\n")[:-1]
            if actual[:len(expected)] != expected:
                msg = f"expected stdout is not the start of CPython's output: {expected!r} vs {actual[:len(expected) + 1]!r}"
            elif exit_code == 1 and p.rc == 0 and len(actual) <= len(expected) and not expected:
                msg = "CPython prints nothing, so this program may not reach the overflow"
    except (ValueError, SyntaxError) as exc:
        msg = str(exc)
    if msg:
        with lock:
            problems.append(f"{path.relative_to(ROOT)}: {msg}")


# ---------------------------------------------------------------------- main

def main() -> int:
    ap = argparse.ArgumentParser(description="canopy test harness (see the module docstring)")
    ap.add_argument("--canopy", default=os.environ.get("CANOPY", str(ROOT / "canopy")))
    ap.add_argument("--cc", default=os.environ.get("CC", "cc"))
    ap.add_argument("--python", default=sys.executable, help="the CPython that serves as the oracle")
    ap.add_argument("--runtime", default="runtime", help="runtime directory relative to the repository root")
    ap.add_argument("--mypy", default=os.environ.get("MYPY"))
    ap.add_argument("--require-mypy", action="store_true")
    ap.add_argument("--opt", choices=("O1", "O2"), default="O2",
                    help="C compiler optimization level for runtime and generated C (default: O2)")
    ap.add_argument("--split-kb", type=int, default=1024,
                    help="use strict-C11 split-TU compilation when emitted C >= this many KiB (default: 1024)")
    ap.add_argument("--no-cache", action="store_true",
                    help="disable persistent rt/split/mypy/oracle caches and build everything fresh")
    ap.add_argument("--cache-dir", default=None,
                    help="override persistent cache directory (default: $CANOPY_TEST_CACHE_DIR or user cache dir)")
    ap.add_argument("--timeout", type=float, default=30.0)
    ap.add_argument("--max-mem-mb", type=int, default=2048,
                    help="memory cap per child process group (macOS: physical footprint, counts compressed and swapped pages)")
    ap.add_argument("--max-out-mb", type=int, default=16, help="captured output cap per child stream")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("-k", action="append", default=[], metavar="SUBSTR")
    ap.add_argument("--only", action="append", default=[], metavar="GROUP[,GROUP...]",
                    help=f"run only the named group(s) (repeatable or comma-separated; choices: {', '.join(GROUPS)})")
    ap.add_argument("--keep", metavar="DIR")
    ap.add_argument("--self-check", action="store_true")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()
    only_groups: list[str] = []
    for raw in args.only:
        for g in raw.split(","):
            g = g.strip()
            if not g:
                continue
            if g not in GROUPS:
                ap.error(f"argument --only: invalid choice: {g!r} (choose from {', '.join(repr(x) for x in GROUPS)})")
            only_groups.append(g)
    LIMITS["rss"] = args.max_mem_mb << 20
    LIMITS["out"] = args.max_out_mb << 20
    if args.self_check:
        return self_check(args)

    canopy = Path(args.canopy)
    if not canopy.is_file() or not os.access(canopy, os.X_OK):
        print(f"error: compiler not found or not executable: {canopy}\n"
              f"       build it first (odin build ...), or pass --canopy PATH / set CANOPY.")
        return 2
    if shutil.which(args.cc) is None:
        print(f"error: C compiler {args.cc!r} not found (use --cc)")
        return 2
    wanted = set(only_groups) or set(GROUPS)
    stop_event = threading.Event()
    work = Path(args.keep).resolve() if args.keep else Path(tempfile.mkdtemp(prefix="canopy-tests-"))
    with managed_work_dir(work, keep=bool(args.keep), stop_event=stop_event):
        work.mkdir(parents=True, exist_ok=True)
        ctx = Ctx(args, work, stop_event=stop_event)

        def selected(name: str) -> bool:
            return not args.k or any(k in name for k in args.k)

        run_files = sorted((HERE / "run").glob("*.py"))
        multi_files = sorted((HERE / "multi").glob("*/main.py"))
        warn_files = sorted((HERE / "warnings").glob("*.py"))
        reject_files = sorted((HERE / "reject").glob("*.py"))
        rt_files = sorted((HERE / "runtime_errors").glob("*.py"))

        # Launch mypy concurrently in the background (with persistent cache) while runtime & tests build.
        mypy_note = ""
        mypy_key: str | None = None
        mypy_ex: concurrent.futures.ThreadPoolExecutor | None = None
        mypy_fut: concurrent.futures.Future[list[Result]] | None = None
        mypy_missing_job: tuple[str, str, Callable[[], Result]] | None = None
        if "mypy" in wanted:
            cmd = find_mypy(args.mypy)
            if cmd is None:
                mypy_note = "mypy is NOT installed: `mypy --strict` on tests/run was SKIPPED"
                if args.require_mypy:
                    mypy_missing_job = ("mypy", "mypy", lambda: Result("mypy", "mypy", "fail", "mypy required but not available"))
            else:
                mypy_files = [f for f in run_files + rt_files if selected(f"mypy/{f.parent.name}/{f.name}") or selected(f"mypy/{f.name}")]
                if mypy_files:
                    if ctx.cache_root is not None:
                        mypy_key = hc.mypy_cache_key(cmd, ctx.python)

                    def _run_mypy_bg(
                        cmd: list[str] = cmd,
                        files: list[Path] = mypy_files,
                        mk: str | None = mypy_key,
                    ) -> list[Result]:
                        if ctx.stop_event.is_set():
                            return []
                        if ctx.cache_root is not None and mk is not None:
                            with hc.try_exclusive_lock(ctx.cache_root / "mypy" / f"{mk}.lock") as locked:
                                if locked:
                                    return run_mypy(cmd, files, ctx.cache_root / "mypy" / mk)
                        tmp_cache = work / "mypy-cache"
                        try:
                            return run_mypy(cmd, files, tmp_cache)
                        finally:
                            if not ctx.keep:
                                shutil.rmtree(tmp_cache, ignore_errors=True)

                    mypy_ex = concurrent.futures.ThreadPoolExecutor(max_workers=1)
                    mypy_fut = mypy_ex.submit(_run_mypy_bg)

        err = build_rt(ctx)
        if err:
            stop_event.set()
            if mypy_ex is not None:
                mypy_ex.shutdown(wait=False, cancel_futures=True)
            print(f"error: cannot build the runtime: {err}")
            return 2

        jobs: list[tuple[str, str, Callable[[], Result]]] = []
        reject_files += write_inline_reject(work / "inline_reject")
        chain_run_files, chain_rt_files = write_inline_chains(work / "inline_chains")
        if "run" in wanted:
            jobs += [("run", f"run/{f.name}", (lambda f=f: test_run(ctx, f))) for f in run_files]
        if "multi" in wanted:
            jobs += [("multi", f"multi/{f.parent.name}/main.py", (lambda f=f: test_multi(ctx, f))) for f in multi_files]
            jobs.append(("multi", "multi/search-path-cli", (lambda: test_multi_cli_path(ctx))))
            jobs.append(("multi", "multi/search-path-pythonpath", (lambda: test_multi_pythonpath(ctx))))
            jobs.append(("multi", "multi/search-path-pth", (lambda: test_multi_site_pth(ctx))))
            jobs.append(("multi", "multi/search-path-namespace", (lambda: test_multi_namespace_split(ctx))))
            jobs.append(("multi", "multi/search-path-precedence", (lambda: test_multi_precedence(ctx))))
            jobs.append(("multi", "multi/search-path-cache", (lambda: test_multi_third_party_cache(ctx))))
            jobs.append(("multi", "multi/third-party-c-fallback", (lambda: test_multi_third_party_c_fallback(ctx))))
            jobs.append(("multi", "multi/third-party-ext-fallback", (lambda: test_multi_third_party_ext_fallback(ctx))))
            jobs.append(("multi", "multi/third-party-ext-reject", (lambda: test_multi_third_party_ext_reject(ctx))))
            jobs.append(("multi", "multi/third-party-mpmath-patterns", (lambda: test_multi_third_party_mpmath_patterns(ctx))))
            jobs.append(("multi", "multi/third-party-sys-argv-slice", (lambda: test_multi_third_party_sys_argv_slice(ctx))))
        if "warnings" in wanted:
            jobs += [("warnings", f"warnings/{f.name}", (lambda f=f: test_warnings(ctx, f))) for f in warn_files]
            if warn_files:
                target = next((f for f in warn_files if f.name == "example_person.py"), warn_files[0])
                jobs.append(("warnings", f"warnings/error-driver {target.name}", (lambda f=target: test_warning_error_driver(ctx, f))))
        for grp, folder in (("dynamic", "dynamic"), ("gap", "codon_gap")):
            if grp in wanted:
                jobs += [(grp, f"{grp}/{f.name}", (lambda f=f, grp=grp: test_run(ctx, f, grp)))
                         for f in sorted((HERE / folder).glob("*.py"))]
        if "dynamic" in wanted:
            jobs += [("dynamic", f"dynamic/{f.name}", (lambda f=f: test_run(ctx, f, "dynamic"))) for f in chain_run_files]
        if "runtime" in wanted:
            jobs += [("runtime", f"runtime/{f.name}", (lambda f=f: test_runtime(ctx, f))) for f in chain_rt_files]
        if "reject" in wanted:
            jobs += [("reject", f"reject/{f.name}", (lambda f=f: test_reject(ctx, f))) for f in reject_files]
        if "runtime" in wanted:
            jobs += [("runtime", f"runtime/{f.name}", (lambda f=f: test_runtime(ctx, f))) for f in rt_files]
        if "smoke" in wanted and run_files:
            names = {f.name: f for f in run_files}
            smoke = [names[n] for n in SMOKE_PREFERRED if n in names] or run_files[:2]
            jobs += [("smoke", f"smoke/{f.name}", (lambda f=f: test_smoke(ctx, f))) for f in smoke]
            jobs.append(("smoke", f"smoke/copied-binary {smoke[0].name} (canopy copied alone, no CANOPY_RUNTIME)",
                         (lambda f=smoke[0]: test_copied_binary(ctx, f))))
            jobs.append(("smoke", f"smoke/default-output {smoke[0].name} (canopy prog.py, no -o)",
                         (lambda f=smoke[0]: test_default_output(ctx, f))))
            jobs.append(("smoke", f"smoke/strip-and-no-strip {smoke[0].name}",
                         (lambda f=smoke[0]: test_strip_and_no_strip(ctx, f))))
            jobs.append(("smoke", f"smoke/split-runtime-cache {smoke[0].name}",
                         (lambda f=smoke[0]: test_split_runtime_cache(ctx, f))))
            jobs.append(("smoke", "smoke/opt-tiers-and-cache",
                         (lambda: test_opt_tiers_and_cache(ctx))))
            jobs.append(("smoke", "smoke/post-prune-dead-cores",
                         (lambda: test_post_prune_dead_cores(ctx))))
            jobs.append(("smoke", "smoke/cc-flag-fallbacks",
                         (lambda: test_cc_flag_fallbacks(ctx))))
            jobs.append(("smoke", "smoke/strip-docstrings",
                         (lambda: test_strip_docstrings(ctx))))
            jobs.append(("smoke", "smoke/ext-lib-probe-missing-unguarded",
                         (lambda: test_ext_lib_probe_missing_unguarded(ctx))))
            jobs.append(("smoke", "smoke/ext-lib-probe-missing-guarded",
                         (lambda: test_ext_lib_probe_missing_guarded(ctx))))
            jobs.append(("smoke", "smoke/ext-lib-probe-cache-and-zero-cost",
                         (lambda: test_ext_lib_probe_cache_and_zero_cost(ctx))))
            jobs.append(("smoke", "smoke/ext-lib-probe-non-retryable-build-err",
                         (lambda: test_ext_lib_probe_non_retryable_build_err(ctx))))
        if "lexer" in wanted:
            for case in lexer_test.collect_cases(ROOT):
                def lex(case: lexer_test.Case = case) -> Result:
                    with test_workdir(ctx, "lexer", case.name) as wd:
                        status, detail = lexer_test.check_case(ctx.canopy, case, wd, ctx.timeout)
                    return Result("lexer", case.name, status, detail)
                jobs.append(("lexer", case.name, lex))
        if mypy_missing_job is not None:
            jobs.append(mypy_missing_job)
        limits_ex: concurrent.futures.ThreadPoolExecutor | None = None
        limits_fut: concurrent.futures.Future[list[tuple[str, str]]] | None = None
        if "limits" in wanted and selected("limits"):
            # Run limits.check_limits() concurrently alongside the main worker pool (~3.5s saved).
            limits_ex = concurrent.futures.ThreadPoolExecutor(max_workers=1)
            limits_fut = limits_ex.submit(limits.check_limits)
        if "portable" in wanted:
            jobs += [("portable", f"portable/{f.name}", (lambda f=f: test_portable_file(f)))
                     for f in sorted(ctx.runtime.iterdir()) if f.suffix in (".c", ".h", ".inc")]
            jobs.append(("portable", "portable/checker-self-test", test_portable_selftest))
            jobs.append(("portable", "portable/edge-differential (tests/edge_check.py)", (lambda: test_edge_check(ctx))))
        jobs = [j for j in jobs if selected(j[1])]

        # LPT scheduling: start the slowest tests (inline chains, heavy stdlib/split/multi/smoke) first
        # so they run in parallel from t=0 and never leave a long single-core tail at the end.
        _HEAVY_CHAINS = ("chain_arith", "chain_compare", "chain_logic", "chain_unary_ternary", "chain_module_level")
        _HEAVY_HINTS = ("stdlib_", "mt_", "fastapi_", "zipimport_", "marshal_", "pep530_", "pep563_",
                        "exc_info_", "native_func", "native_ast", "select_subprocess", "err_random_",
                        "str_append_large", "gen_sum_range_memory", "chain_")
        _SPLIT_CAND_NAMES: set[str] = set()
        for _grp_name, _dir_name in (("run", "run"), ("dynamic", "dynamic"), ("gap", "codon_gap"), ("warnings", "warnings")):
            if _grp_name in wanted:
                for _fp in (HERE / _dir_name).glob("*.py"):
                    if hc.predict_split_candidate(_fp):
                        _SPLIT_CAND_NAMES.add(f"{_grp_name}/{_fp.name}")

        def _job_priority(j: tuple[str, str, Callable[[], Result]]) -> int:
            g, n, _ = j
            if any(h in n for h in _HEAVY_CHAINS):
                return 0
            if n in _SPLIT_CAND_NAMES or g in ("multi", "smoke") or any(h in n for h in _HEAVY_HINTS):
                return 1
            if g in ("run", "dynamic", "gap", "warnings", "runtime"):
                return 2
            return 3

        jobs.sort(key=_job_priority)

        def run_job(fn: Callable[[], Result], g: str, n: str) -> Result:
            if ctx.stop_event.is_set():
                return Result(g, n, "skip", "interrupted")
            return fn()

        counts = {g: [0, 0, 0] for g in GROUPS}  # pass, fail, skip
        failures: list[Result] = []
        ex = concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs))
        futures: dict[concurrent.futures.Future[Result], tuple[str, str]] = {}
        try:
            futures = {ex.submit(run_job, fn, g, n): (g, n) for g, n, fn in jobs}
            for fut in concurrent.futures.as_completed(futures):
                g, n = futures[fut]
                try:
                    r = fut.result()
                except Exception as exc:  # a harness bug must not look like a pass
                    r = Result(g, n, "fail", f"harness error: {exc!r}")
                idx = {"pass": 0, "fail": 1, "skip": 2}[r.status]
                counts[g][idx] += 1
                if r.status == "fail":
                    failures.append(r)
                    tags = "".join(f"[{lab}] " for lab in limits.LABELS if f"[{lab}]" in r.detail)
                    print(f"FAIL {tags}{r.name}\n{indent(r.detail)}\n", flush=True)
                elif r.status == "pass" and args.verbose:
                    print(f"pass {r.name}", flush=True)
                elif r.status == "pass" and r.detail and args.verbose:
                    print(indent(r.detail))
        except BaseException:
            stop_event.set()
            if mypy_ex is not None:
                mypy_ex.shutdown(wait=False, cancel_futures=True)
            if limits_ex is not None:
                limits_ex.shutdown(wait=False, cancel_futures=True)
            ex.shutdown(wait=False, cancel_futures=True)
            pending = [f for f in futures if not f.done()]
            _, not_done = concurrent.futures.wait(pending, timeout=3.0) if pending else (set(), set())
            if not not_done:
                ex.shutdown(wait=True)
            raise
        else:
            ex.shutdown(wait=True)

        if mypy_fut is not None:
            try:
                mypy_results = mypy_fut.result()
            finally:
                assert mypy_ex is not None
                mypy_ex.shutdown(wait=True)
            for r in mypy_results:
                if not selected(r.name):
                    continue
                idx = {"pass": 0, "fail": 1, "skip": 2}[r.status]
                counts["mypy"][idx] += 1
                if r.status == "fail":
                    failures.append(r)
                    tags = "".join(f"[{lab}] " for lab in limits.LABELS if f"[{lab}]" in r.detail)
                    print(f"FAIL {tags}{r.name}\n{indent(r.detail)}\n", flush=True)
                elif r.status == "pass" and args.verbose:
                    print(f"pass {r.name}", flush=True)

        if limits_fut is not None:
            try:
                limit_checks = limits_fut.result()
            finally:
                assert limits_ex is not None
                limits_ex.shutdown(wait=True)
            for n, e in limit_checks:
                if not selected(n):
                    continue
                r = Result("limits", n, "fail" if e else "pass", e)
                idx = {"pass": 0, "fail": 1, "skip": 2}[r.status]
                counts["limits"][idx] += 1
                if r.status == "fail":
                    failures.append(r)
                    print(f"FAIL {r.name}\n{indent(r.detail)}\n", flush=True)
                elif r.status == "pass" and args.verbose:
                    print(f"pass {r.name}", flush=True)

        if ctx.cache_root is not None:
            hc.prune_all_caches(
                ctx.cache_root,
                active_split_key=ctx.split_key,
                active_rt_archive=ctx.rt_obj,
                active_mypy_key=mypy_key,
            )

    print("=" * 60)
    if mypy_note:
        print(f"NOTE: {mypy_note}")
    total_p = total_f = 0
    for g in GROUPS:
        p, f, s = counts[g]
        if p + f + s:
            extra = f", {s} skipped" if s else ""
            print(f"{g:8} {p} passed, {f} failed{extra}")
        total_p += p
        total_f += f
    hits = {lab: sum(1 for r in failures if f"[{lab}]" in r.detail) for lab in limits.LABELS}
    print("limit failures: " + ", ".join(f"{lab} {n}" for lab, n in hits.items()))
    print(f"TOTAL    {total_p} passed, {total_f} failed")
    if total_p + total_f == 0:
        print("no tests were selected")
        return 2
    return 1 if total_f else 0


def indent(s: str) -> str:
    return "\n".join("    " + ln for ln in s.split("\n"))


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(128 + signal.SIGINT)
