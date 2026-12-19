#!/usr/bin/env python3
"""Differential check of single programs against python3 (a development tool, not part of run_tests.py).

  python3 tests/difftest.py --canopy PATH [--cc 'cc -O2'] [--keep DIR] program.py...

For each program: run `python3 program.py`, compile it with canopy --emit-c and the harness's cc line, run the binary, and compare
stdout (bytes), the exit code and, when the exit code is not 0, the last line of stderr (CPython's last traceback line).
Every process runs under tests/limits.py run_limited (footprint cap, timeout, output cap, group kill).
Prints PASS/FAIL per program and the first differing lines. Exit status: 1 when anything differs.
"""
import argparse
import shlex
import shutil
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
import limits  # noqa: E402


def run(argv: list[str], cwd: Path | None = None, timeout: float = 60.0) -> limits.Limited:
    return limits.run_limited(argv, timeout, cwd=cwd, max_rss=limits.DEFAULT_RSS, max_out=limits.DEFAULT_OUT)


def last_line(b: bytes) -> str:
    lines = b.decode(errors="replace").strip().splitlines()
    return lines[-1] if lines else ""


def compare(path: Path, canopy: str, cc: list[str], wd: Path, rt_o: Path) -> tuple[bool, str]:
    path = path.resolve()
    exp = run(["env", "PYTHONHASHSEED=0", sys.executable, "-X", "utf8", "-B", str(path)], cwd=path.parent)
    if exp.rc is None or exp.rc < 0:
        reason = f"[{exp.limit}]" if exp.limit else f"rc {exp.rc}"
        return False, f"python3 oracle failed ({reason})"
    csrc = wd / "out.c"
    exe = wd / "out.bin"
    p = run([canopy, str(path), "--emit-c", str(csrc)])
    if p.rc != 0:
        reason = f" [{p.limit}]" if p.limit else ""
        return False, f"canopy rejected the program{reason}:\n" + (p.err + p.out).decode(errors="replace")[-1500:]
    q = run(cc + [str(csrc), str(rt_o), "-lm", "-o", str(exe)])
    if q.rc != 0:
        reason = f" [{q.limit}]" if q.limit else ""
        return False, f"the C compiler failed{reason}:\n" + q.err.decode(errors="replace")[-2500:]
    got = run([str(exe)], cwd=path.parent)
    if got.rc is None:
        return False, f"compiled binary hit [{got.limit}] (peak {got.peak_rss / (1024 * 1024):.1f} MiB)"
    ok = got.rc == exp.rc and got.out == exp.out
    if exp.rc != 0 and last_line(got.err) != last_line(exp.err):
        ok = False
    report = f"exit {got.rc} (python3: {exp.rc})"
    if not ok:
        eo = exp.out.decode(errors="replace").splitlines()
        go = got.out.decode(errors="replace").splitlines()
        shown = 0
        for i in range(max(len(eo), len(go))):
            a = eo[i] if i < len(eo) else "<none>"
            b = go[i] if i < len(go) else "<none>"
            if a != b and shown < 12:
                report += f"\n  stdout line {i + 1}\n    python3: {a}\n    canopy:  {b}"
                shown += 1
        if exp.rc != 0 or got.rc != 0:
            report += f"\n  last stderr line\n    python3: {last_line(exp.err)}\n    canopy:  {last_line(got.err)}"
    return ok, report


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--canopy", required=True)
    ap.add_argument("--cc", default="cc -std=c11 -pedantic-errors -Wall -Wextra -Werror -O1")
    ap.add_argument("--keep", metavar="DIR", help="keep generated C, runtime object, and binaries in DIR")
    ap.add_argument("programs", nargs="+")
    args = ap.parse_args()
    cc = shlex.split(args.cc) + [f"-I{ROOT / 'runtime'}"]
    bad = 0
    wd = Path(args.keep).resolve() if args.keep else Path(tempfile.mkdtemp(prefix="difftest."))
    wd.mkdir(parents=True, exist_ok=True)
    try:
        rt_o = wd / "rt.o"
        r = run(cc + ["-c", str(ROOT / "runtime" / "rt.c"), "-o", str(rt_o)])
        if r.rc != 0:
            reason = f" [{r.limit}]" if r.limit else ""
            print(f"the runtime does not compile{reason}:\n" + r.err.decode(errors="replace")[-3000:])
            return 1
        for name in args.programs:
            ok, report = compare(Path(name), args.canopy, cc, wd, rt_o)
            print(("PASS " if ok else "FAIL ") + name + " " + ("" if ok else report))
            bad += 0 if ok else 1
    finally:
        if not args.keep:
            shutil.rmtree(wd, ignore_errors=True)
    print(f"{len(args.programs) - bad} passed, {bad} failed")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
