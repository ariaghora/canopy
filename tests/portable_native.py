#!/usr/bin/env python3
"""Build the C that canopy emits for the test programs with the C compiler of THIS machine and compare each program with python3.  Standard library only.

    python3 tests/portable_native.py [--cc clang] [--canopy PATH] [--groups run dynamic codon_gap warnings multi] [-k SUBSTR] [-j 4]

The flags are -std=c11 -pedantic-errors -Wall -Wextra -Werror -O2 and -lm, the flags of the GCC 14 check in tests/portable_cc.py, without Docker.  This
is the check of the macOS-first decision (docs/GAPS.md): run it on a Mac with Apple clang.  The host emits the C (`canopy FILE --emit-c`) and runs
python3 (PYTHONHASHSEED=0) as the oracle; stdout and the exit code of the built program must equal python3's.  Programs that must be rejected
(`# expect-error`) are skipped.  Every process runs through tests/limits.py.  Exit 0 when every emitted program compiled and matched.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
import limits  # noqa: E402
import portable_cc as pc  # noqa: E402

FLAGS = ["-std=c11", "-pedantic-errors", "-Wall", "-Wextra", "-Werror", "-O2"]

EXT_UNITS = {
    "rt_core_sqlite3": ("rt_reg_mod__sqlite3(", "CANOPY_WITH_SQLITE3", "sqlite3", ["-lsqlite3"], ""),
    "rt_core_pyexpat": ("rt_reg_mod_pyexpat(", "CANOPY_WITH_PYEXPAT", "expat", ["-lexpat"], ""),
    "rt_core_zlib": ("rt_reg_mod_zlib(", "CANOPY_WITH_ZLIB", "zlib", ["-lz"], ""),
    "rt_core_bz2": ("rt_reg_mod__bz2(", "CANOPY_WITH_BZ2", "bzip2", ["-lbz2"], ""),
    "rt_core_lzma": ("rt_reg_mod__lzma(", "CANOPY_WITH_LZMA", "liblzma", ["-llzma"], "xz"),
    "rt_core_ssl": ("rt_reg_mod__ssl(", "CANOPY_WITH_SSL", "openssl", ["-lssl", "-lcrypto"], "openssl@3"),
    "rt_core_hashlib": ("rt_reg_mod__hashlib(", "CANOPY_WITH_HASHLIB", "libcrypto", ["-lcrypto"], "openssl@3"),
}


def resolve_pkg(pkg_name: str, fallback_libs: list[str], homebrew_pkg: str = "") -> tuple[list[str], list[str]]:
    cflags: list[str] = []
    libs: list[str] = []
    try:
        r = subprocess.run(["pkg-config", "--cflags", pkg_name], capture_output=True, text=True, timeout=10)
        if r.returncode == 0 and r.stdout.strip():
            cflags = r.stdout.split()
        r = subprocess.run(["pkg-config", "--libs", pkg_name], capture_output=True, text=True, timeout=10)
        if r.returncode == 0 and r.stdout.strip():
            libs = r.stdout.split()
    except OSError:
        pass
    if not libs:
        if homebrew_pkg:
            for pfx in ("/opt/homebrew/opt", "/usr/local/opt"):
                inc = Path(pfx) / homebrew_pkg / "include"
                lib = Path(pfx) / homebrew_pkg / "lib"
                if inc.is_dir() and not cflags:
                    cflags.append(f"-I{inc}")
                if lib.is_dir():
                    libs.append(f"-L{lib}")
                if inc.is_dir() or lib.is_dir():
                    break
        libs.extend(fallback_libs)
    return cflags, libs


EXT_FLAGS = {stem: resolve_pkg(pkg, fb, hb) for stem, (_, _, pkg, fb, hb) in EXT_UNITS.items()}


def build_and_run(cc: str, rt_obj: Path, it: pc.Item) -> str:
    """"" for a program that compiled and matched python3, else a one-line reason."""
    assert it.dir is not None
    exe = it.dir / "bin"
    prog_src = (it.dir / "prog.c").read_text("utf-8", "replace")
    extra_libs: list[str] = []
    for stem, (marker, _, _, _, _) in EXT_UNITS.items():
        if marker in prog_src:
            extra_libs.extend(EXT_FLAGS[stem][1])
    c = pc.run([cc, *FLAGS, f"-I{ROOT / 'runtime'}", str(it.dir / "prog.c"), str(rt_obj), "-lm", *extra_libs, "-o", str(exe)], 300)
    if c.rc != 0:
        return f"COMPILE {it.ident}: " + c.err.decode("utf-8", "replace").strip()[:400]
    r = pc.run([str(exe), *it.args], 60, cwd=it.dir)
    err_problem = pc.rt.stderr_problem(it.exp_rc, it.exp_err, r.err)
    if r.rc == it.exp_rc and r.out == it.exp_out and not err_problem:
        return ""
    return (f"DIFFERS {it.ident}: exit python3 {it.exp_rc}, binary {r.rc}; stdout {'equal' if r.out == it.exp_out else 'differs'}"
            + (f"; {err_problem}" if err_problem else ""))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cc", default="clang")
    ap.add_argument("--canopy", default=str(ROOT / "canopy"))
    ap.add_argument("--groups", nargs="+", default=["run", "dynamic", "codon_gap", "warnings", "multi"], choices=[*pc.GROUP_DIRS, "multi"])
    ap.add_argument("-k", action="append", default=[], metavar="SUBSTR")
    ap.add_argument("-j", "--jobs", type=int, default=4)
    ap.add_argument("--show", type=int, default=12)
    args = ap.parse_args()
    canopy = Path(args.canopy).resolve()
    if not canopy.is_file():
        print(f"error: compiler not found: {canopy}")
        return 2
    ver = pc.run([args.cc, "--version"], 60)
    if ver.rc != 0:
        print(f"error: C compiler not found: {args.cc}")
        return 2
    print("compiler:", ver.out.decode("utf-8", "replace").strip().split("\n")[0], "|", "flags:", " ".join(FLAGS), "-lm")
    work = Path(tempfile.mkdtemp(prefix="portable_native_"))
    r = pc.run([args.cc, *FLAGS, f"-I{ROOT / 'runtime'}", "-fsyntax-only", str(ROOT / "runtime" / "rt.c")], 300)
    if r.rc != 0:
        print("runtime/rt.c did not compile:\n" + r.err.decode("utf-8", "replace")[:1500])
        return 1
    ext_defines = [f"-D{macro}" for (_, macro, _, _, _) in EXT_UNITS.values()]
    ext_cflags = [flag for (cf, _) in EXT_FLAGS.values() for flag in cf]
    r_ext = pc.run([args.cc, *FLAGS, *ext_defines, *ext_cflags, f"-I{ROOT / 'runtime'}", "-fsyntax-only", str(ROOT / "runtime" / "rt.c")], 300)
    if r_ext.rc != 0:
        print("runtime/rt.c (with ext units) did not compile:\n" + r_ext.err.decode("utf-8", "replace")[:1500])
        return 1
    rt_srcs = sorted((ROOT / "runtime").glob("rt_*.c"))
    rt_objs: list[Path] = []
    def compile_rt(src: Path) -> tuple[Path, pc.Run]:
        obj = work / (src.stem + ".o")
        cflags = ([f"-D{EXT_UNITS[src.stem][1]}"] + EXT_FLAGS[src.stem][0]) if src.stem in EXT_UNITS else []
        return obj, pc.run([args.cc, *FLAGS, *cflags, f"-I{ROOT / 'runtime'}", "-c", str(src), "-o", str(obj)], 300)
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
        for obj, res in ex.map(compile_rt, rt_srcs):
            if res.rc != 0:
                print(f"{obj.stem}.c did not compile:\n" + res.err.decode("utf-8", "replace")[:1500])
                return 1
            rt_objs.append(obj)
    rt_obj = work / "libcanopy_rt.a"
    ar = pc.run(["ar", "rcs", str(rt_obj), *(str(p) for p in rt_objs)], 120)
    if ar.rc != 0:
        print("ar rcs failed:\n" + ar.err.decode("utf-8", "replace")[:1500])
        return 1
    items = pc.collect(args.groups, args.k)
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
        items = list(ex.map(lambda i: pc.prepare(canopy, i, work), items))
        ready = [i for i in items if i.dir is not None]
        skipped = [i for i in items if i.dir is None]
        results = list(ex.map(lambda i: build_and_run(args.cc, rt_obj, i), ready))
    failures = [x for x in results if x]
    for f in failures[:args.show]:
        print(f)
    per_group: dict[str, list[int]] = {}
    for it, res in zip(ready, results):
        g = it.ident.split("_", 1)[0] if not it.ident.startswith("codon_gap") else "codon_gap"
        row = per_group.setdefault(g, [0, 0])
        row[0] += 1
        row[1] += 0 if res else 1
    print("=" * 60)
    for g, (n, ok) in per_group.items():
        print(f"{g:10} {ok} of {n} match python3")
    print(f"{args.cc}: {len(items)} programs, {len(ready)} emitted, {len(skipped)} skipped, {len(ready) - len(failures)} compiled and match python3 "
          f"(stdout and exit code), {sum(1 for x in failures if x.startswith('COMPILE'))} compile failures, "
          f"{sum(1 for x in failures if x.startswith('DIFFERS'))} mismatches")
    for it in skipped[:5]:
        print(f"  skipped {it.ident}: {it.note}")
    shutil.rmtree(work, ignore_errors=True)
    return 0 if ready and not failures else 1


if __name__ == "__main__":
    sys.exit(main())
