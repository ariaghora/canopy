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
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
import portable_cc as pc  # noqa: E402

FLAGS = ["-std=c11", "-pedantic-errors", "-Wall", "-Wextra", "-Werror", "-O2"]
LARGE_C_BYTES_DEFAULT = 4 * 1024 * 1024
LARGE_RSS_MB = 4096

EXT_UNITS = {
    "rt_core_sqlite3": ("rt_reg_mod__sqlite3(", "CANOPY_WITH_SQLITE3", "sqlite3", ["-lsqlite3"], ""),
    "rt_core_pyexpat": ("rt_reg_mod_pyexpat(", "CANOPY_WITH_PYEXPAT", "expat", ["-lexpat"], ""),
    "rt_core_zlib": ("rt_reg_mod_zlib(", "CANOPY_WITH_ZLIB", "zlib", ["-lz"], ""),
    "rt_core_bz2": ("rt_reg_mod__bz2(", "CANOPY_WITH_BZ2", "bzip2", ["-lbz2"], ""),
    "rt_core_lzma": ("rt_reg_mod__lzma(", "CANOPY_WITH_LZMA", "liblzma", ["-llzma"], "xz"),
    "rt_core_ssl": ("rt_reg_mod__ssl(", "CANOPY_WITH_SSL", "openssl", ["-lssl", "-lcrypto"], "openssl@3"),
    "rt_core_hashlib": ("rt_reg_mod__hashlib(", "CANOPY_WITH_HASHLIB", "libcrypto", ["-lcrypto"], "openssl@3"),
    "rt_core_ctypes": ("rt_reg_mod__ctypes(", "CANOPY_WITH_CTYPES", "libffi", ["-lffi"], "libffi"),
    "rt_core_cffi_backend": ("rt_reg_mod__cffi_backend(", "CANOPY_WITH_CFFI_BACKEND", "libffi", ["-lffi"], "libffi"),
    "rt_core_cffi_shim": ("rt_reg_mod__cffi_backend(", "CANOPY_WITH_CFFI_BACKEND", "libffi", ["-lffi"], "libffi"),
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


def _format_failure(res: pc.limits.Limited) -> str:
    err = res.err.decode("utf-8", "replace").strip()
    if res.limit:
        peak_mb = res.peak_rss / (1024 * 1024)
        extra = f": {err[:300]}" if err else ""
        return f"[{res.limit}] (peak {peak_mb:.1f} MiB){extra}"
    return err[:400] if err else f"exit code {res.rc}"


def _write_strict_cc_wrapper(cc: str, work: Path) -> Path:
    """POSIX sh wrapper that enforces exact FLAGS on every -c compile invocation in split-TU builds."""
    wrapper = work / "strict_cc.sh"
    cc_q = shlex.quote(cc)
    flags_q = " ".join(shlex.quote(f) for f in FLAGS)
    wrapper.write_text(
        "#!/bin/sh\n"
        'for a in "$@"; do\n'
        '  if [ "$a" = "-c" ]; then\n'
        f'    exec {cc_q} "$@" {flags_q}\n'
        "  fi\n"
        "done\n"
        f'exec {cc_q} "$@"\n',
        encoding="utf-8",
    )
    wrapper.chmod(0o755)
    return wrapper


def _prune_split_cache(split_cache: Path, max_tu_bytes: int = 256 * 1024 * 1024) -> None:
    """Keep all rt-*.o entries and cap tu-*.o total size (LRU by mtime) so peak disk stays bounded."""
    try:
        entries: list[tuple[float, int, Path]] = []
        total = 0
        for p in split_cache.glob("tu-*.o"):
            try:
                st = p.stat()
            except OSError:
                continue
            entries.append((st.st_mtime, st.st_size, p))
            total += st.st_size
        if total <= max_tu_bytes:
            return
        entries.sort()
        for _, sz, p in entries:
            if total <= max_tu_bytes:
                break
            try:
                p.unlink()
                total -= sz
            except OSError:
                pass
    except OSError:
        pass


def build_and_run(
    cc: str,
    rt_obj: Path,
    it: pc.Item,
    *,
    canopy: Path,
    strict_cc: Path | None = None,
    split_cache: Path | None = None,
    split_bytes: int = LARGE_C_BYTES_DEFAULT,
    monolithic: bool = False,
    compile_timeout: float = 300.0,
    max_mem_mb: int = 2048,
    large_sem: threading.Semaphore | None = None,
    keep: bool = False,
    stop_event: threading.Event | None = None,
) -> tuple[str, bool]:
    """Return (error_line, used_split); empty error_line when compiled and matched python3."""
    assert it.dir is not None
    if stop_event is not None and stop_event.is_set():
        return "", False
    exe = it.dir / "bin"
    prog_c = it.dir / "prog.c"
    prog_size = prog_c.stat().st_size
    use_split = (not monolithic) and (strict_cc is not None) and (split_cache is not None) and (prog_size >= split_bytes)
    if use_split:
        assert strict_cc is not None and split_cache is not None
        if not keep:
            prog_c.unlink(missing_ok=True)
        rss = max(max_mem_mb, LARGE_RSS_MB)
        cmd = [
            "env",
            "CANOPY_SPLIT_STRICT=1",
            f"CANOPY_CACHE_DIR={split_cache}",
            f"CANOPY_RUNTIME={ROOT / 'runtime'}",
            str(canopy),
            str(it.path),
            "-o",
            str(exe),
            "--cc",
            str(strict_cc),
            *it.flags,
        ]
        if large_sem is not None:
            with large_sem:
                c = pc.run(cmd, compile_timeout, rss_mb=rss)
                if not keep:
                    _prune_split_cache(split_cache)
        else:
            c = pc.run(cmd, compile_timeout, rss_mb=rss)
            if not keep:
                _prune_split_cache(split_cache)
    else:
        prog_src = prog_c.read_text("utf-8", "replace")
        extra_libs: list[str] = []
        for stem, (marker, _, _, _, _) in EXT_UNITS.items():
            if marker in prog_src:
                extra_libs.extend(EXT_FLAGS[stem][1])
        is_large = prog_size >= LARGE_C_BYTES_DEFAULT
        rss = max(max_mem_mb, LARGE_RSS_MB) if is_large else max_mem_mb
        cmd = [cc, *FLAGS, f"-I{ROOT / 'runtime'}", str(prog_c), str(rt_obj), "-lm", *extra_libs, "-o", str(exe)]
        if is_large and large_sem is not None:
            with large_sem:
                c = pc.run(cmd, compile_timeout, rss_mb=rss)
        else:
            c = pc.run(cmd, compile_timeout, rss_mb=rss)
    if c.rc != 0:
        return f"COMPILE {it.ident}: {_format_failure(c)}", use_split
    if stop_event is not None and stop_event.is_set():
        return "", use_split
    r = pc.run([str(exe), *it.args], 60, cwd=it.dir, rss_mb=max_mem_mb)
    if r.rc is None:
        return f"DIFFERS {it.ident}: binary hit {_format_failure(r)}", use_split
    err_problem = pc.rt.stderr_problem(it.exp_rc, it.exp_err, r.err)
    if r.rc == it.exp_rc and r.out == it.exp_out and not err_problem:
        return "", use_split
    return (
        f"DIFFERS {it.ident}: exit python3 {it.exp_rc}, binary {r.rc}; stdout {'equal' if r.out == it.exp_out else 'differs'}"
        + (f"; {err_problem}" if err_problem else ""),
        use_split,
    )


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cc", default="clang")
    ap.add_argument("--canopy", default=str(ROOT / "canopy"))
    ap.add_argument("--groups", nargs="+", default=["run", "dynamic", "codon_gap", "warnings", "multi"], choices=[*pc.GROUP_DIRS, "multi"])
    ap.add_argument("-k", action="append", default=[], metavar="SUBSTR")
    ap.add_argument("-j", "--jobs", type=int, default=4)
    ap.add_argument("--max-mem-mb", type=int, default=2048, help="memory cap per child process group (large/split compiles get at least 4096 MiB)")
    ap.add_argument("--timeout", type=float, default=300.0, help="compile timeout in seconds per program")
    ap.add_argument("--split-kb", type=int, default=LARGE_C_BYTES_DEFAULT // 1024,
                    help="use strict-C11 split-TU compilation when emitted prog.c >= this many KiB (0 = always split)")
    ap.add_argument("--monolithic", action="store_true", help="always compile monolithic --emit-c prog.c instead of split-TU for large tests")
    ap.add_argument("--keep", metavar="DIR", help="keep generated C, build cache, and binaries in DIR")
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
    stop_event = threading.Event()
    work = Path(args.keep).resolve() if args.keep else Path(tempfile.mkdtemp(prefix="portable_native_"))
    with pc.rt.managed_work_dir(work, keep=bool(args.keep), stop_event=stop_event):
        work.mkdir(parents=True, exist_ok=True)
        r = pc.run([args.cc, *FLAGS, f"-I{ROOT / 'runtime'}", "-fsyntax-only", str(ROOT / "runtime" / "rt.c")], args.timeout, rss_mb=args.max_mem_mb)
        if r.rc != 0:
            print("runtime/rt.c did not compile:\n" + _format_failure(r))
            return 1
        ext_defines = [f"-D{macro}" for (_, macro, _, _, _) in EXT_UNITS.values()]
        ext_cflags = [flag for (cf, _) in EXT_FLAGS.values() for flag in cf]
        r_ext = pc.run([args.cc, *FLAGS, *ext_defines, *ext_cflags, f"-I{ROOT / 'runtime'}", "-fsyntax-only", str(ROOT / "runtime" / "rt.c")],
                       args.timeout, rss_mb=args.max_mem_mb)
        if r_ext.rc != 0:
            print("runtime/rt.c (with ext units) did not compile:\n" + _format_failure(r_ext))
            return 1
        rt_srcs = sorted((ROOT / "runtime").glob("rt_*.c"))
        rt_objs: list[Path] = []
        def compile_rt(src: Path) -> tuple[Path, pc.limits.Limited]:
            obj = work / (src.stem + ".o")
            if stop_event.is_set():
                return obj, pc.limits.Limited(0, b"", b"")
            cflags = ([f"-D{EXT_UNITS[src.stem][1]}"] + EXT_FLAGS[src.stem][0]) if src.stem in EXT_UNITS else []
            return obj, pc.run([args.cc, *FLAGS, *cflags, f"-I{ROOT / 'runtime'}", "-c", str(src), "-o", str(obj)], args.timeout, rss_mb=args.max_mem_mb)
        rt_ex = concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs))
        rt_futs: list[concurrent.futures.Future[tuple[Path, pc.limits.Limited]]] = []
        try:
            rt_futs = [rt_ex.submit(compile_rt, src) for src in rt_srcs]
            for fut in rt_futs:
                obj, res = fut.result()
                if res.rc != 0:
                    print(f"{obj.stem}.c did not compile:\n" + _format_failure(res))
                    return 1
                rt_objs.append(obj)
        except BaseException:
            stop_event.set()
            rt_ex.shutdown(wait=False, cancel_futures=True)
            pending = [f for f in rt_futs if not f.done()]
            _, not_done = concurrent.futures.wait(pending, timeout=3.0) if pending else (set(), set())
            if not not_done:
                rt_ex.shutdown(wait=True)
            raise
        else:
            rt_ex.shutdown(wait=True)
        rt_obj = work / "libcanopy_rt.a"
        ar = pc.run(["ar", "rcs", str(rt_obj), *(str(p) for p in rt_objs)], 120, rss_mb=args.max_mem_mb)
        if ar.rc != 0:
            print("ar rcs failed:\n" + _format_failure(ar))
            return 1
        if not args.keep:
            for obj in rt_objs:
                obj.unlink(missing_ok=True)
        strict_cc = None if args.monolithic else _write_strict_cc_wrapper(args.cc, work)
        split_cache = None if args.monolithic else (work / "split_cache")
        large_sem = threading.Semaphore(1)
        split_bytes = max(0, args.split_kb) * 1024
        items = pc.collect(args.groups, args.k)

        def process_item(it: pc.Item) -> tuple[pc.Item, bool, str, bool]:
            if stop_event.is_set():
                return it, False, "", False
            item_dir = work / it.ident
            try:
                it = pc.prepare(canopy, it, work)
                if it.dir is None or stop_event.is_set():
                    return it, False, "", False
                err, used_split = build_and_run(
                    args.cc,
                    rt_obj,
                    it,
                    canopy=canopy,
                    strict_cc=strict_cc,
                    split_cache=split_cache,
                    split_bytes=split_bytes,
                    monolithic=args.monolithic,
                    compile_timeout=args.timeout,
                    max_mem_mb=args.max_mem_mb,
                    large_sem=large_sem,
                    keep=bool(args.keep),
                    stop_event=stop_event,
                )
                return it, True, err, used_split
            finally:
                if not args.keep:
                    shutil.rmtree(it.dir or item_dir, ignore_errors=True)

        ex = concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs))
        futs: list[concurrent.futures.Future[tuple[pc.Item, bool, str, bool]]] = []
        try:
            futs = [ex.submit(process_item, it) for it in items]
            processed = [fut.result() for fut in futs]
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

        ready = [it for it, is_ready, _, _ in processed if is_ready]
        skipped = [it for it, is_ready, _, _ in processed if not is_ready]
        results = [err for _, is_ready, err, _ in processed if is_ready]
        split_count = sum(1 for _, is_ready, _, used in processed if is_ready and used)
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
        split_note = f" ({split_count} split-TU)" if split_count else ""
        print(f"{args.cc}: {len(items)} programs, {len(ready)} emitted{split_note}, {len(skipped)} skipped, {len(ready) - len(failures)} compiled and match python3 "
              f"(stdout and exit code), {sum(1 for x in failures if x.startswith('COMPILE'))} compile failures, "
              f"{sum(1 for x in failures if x.startswith('DIFFERS'))} mismatches")
        for it in skipped[:5]:
            print(f"  skipped {it.ident}: {it.note}")
        return 0 if ready and not failures else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(128 + signal.SIGINT)
