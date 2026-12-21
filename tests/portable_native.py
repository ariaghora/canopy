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
import harness_cache as hc  # noqa: E402

FLAGS = ["-std=c11", "-pedantic-errors", "-Wall", "-Wextra", "-Werror", "-O2"]
LARGE_C_BYTES_DEFAULT = 1024 * 1024
LARGE_RSS_MB = 4096

EXT_UNITS = hc.EXT_UNITS
EXT_FLAGS = hc.resolve_all_ext_flags()


def _format_failure(res: pc.limits.Limited) -> str:
    err = res.err.decode("utf-8", "replace").strip()
    if res.limit:
        peak_mb = res.peak_rss / (1024 * 1024)
        extra = f": {err[:300]}" if err else ""
        return f"[{res.limit}] (peak {peak_mb:.1f} MiB){extra}"
    return err[:400] if err else f"exit code {res.rc}"


def _prepare_oracle(
    it: pc.Item,
    work: Path,
    *,
    cache_root: Path | None = None,
    py_fp: str = "",
) -> bool:
    """Populate `it.flags`, `it.dir`, and CPython oracle expectation without emitting monolithic C."""
    hdrs = pc.rt.read_run_headers(it.path)
    if hdrs.expect_error:
        it.note = "skipped (expected compile error)"
        return False
    it.flags = list(hdrs.flags)
    d = work / it.ident
    d.mkdir(parents=True, exist_ok=True)
    is_multi = it.ident.startswith("multi_")
    oracle_key = ""
    if cache_root is not None and py_fp and hc.is_oracle_cacheable(it.path, is_multi=is_multi):
        oracle_key = hc.oracle_cache_key(py_fp, it.path, it.args, is_multi=is_multi)
        cached = hc.oracle_get(cache_root, oracle_key)
        if cached is not None:
            it.exp_rc, it.exp_out, it.exp_err = cached
            it.dir = d
            return True
    exp = pc.run(["env", "PYTHONHASHSEED=0", sys.executable, "-X", "utf8", "-B", str(it.path), *it.args], 60, cwd=it.cwd)
    if exp.rc is None or exp.rc < 0:
        reason = f"[{exp.limit}]" if exp.limit else f"rc {exp.rc}"
        it.note = f"the python3 oracle run failed ({reason})"
        return False
    if oracle_key and not exp.limit:
        hc.oracle_put(cache_root, oracle_key, exp.rc, exp.out, exp.err, path=it.path)
    it.exp_out, it.exp_rc, it.exp_err = exp.out, exp.rc, exp.err
    it.dir = d
    return True


def build_and_run(
    cc: str,
    rt_obj: Path,
    it: pc.Item,
    *,
    canopy: Path,
    strict_cc: Path | None = None,
    split_cache: Path | None = None,
    cache_root: Path | None = None,
    split_bytes: int = LARGE_C_BYTES_DEFAULT,
    direct_split: bool = False,
    monolithic: bool = False,
    compile_timeout: float = 300.0,
    max_mem_mb: int = 2048,
    large_sem: hc.SplitGate | threading.Semaphore | None = None,
    split_threads: int = 2,
    keep: bool = False,
    stop_event: threading.Event | None = None,
) -> tuple[str, bool]:
    """Return (error_line, used_split); empty error_line when compiled and matched python3."""
    assert it.dir is not None
    if stop_event is not None and stop_event.is_set():
        return "", False
    exe = it.dir / "bin"
    prog_c = it.dir / "prog.c"
    use_split = (not monolithic) and (strict_cc is not None) and (split_cache is not None) and direct_split
    prog_size = 0
    if not use_split:
        if not prog_c.is_file():
            p = pc.run([str(canopy), str(it.path), "--emit-c", str(prog_c), *it.flags], 120, rss_mb=max_mem_mb)
            if p.rc != 0 or not prog_c.is_file():
                return f"COMPILE {it.ident}: canopy --emit-c failed: {_format_failure(p)}", False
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
            f"CANOPY_THREADS={split_threads}",
            str(canopy),
            str(it.path),
            "-o",
            str(exe),
            "--cc",
            str(strict_cc),
            *it.flags,
        ]
        with hc.shared_split_lock(cache_root):
            if large_sem is not None:
                with large_sem:
                    c = pc.run(cmd, compile_timeout, rss_mb=rss)
            else:
                c = pc.run(cmd, compile_timeout, rss_mb=rss)
    else:
        prog_src = prog_c.read_text("utf-8", "replace")
        extra_libs: list[str] = []
        for stem, (marker, _, _, _, _) in EXT_UNITS.items():
            if marker in prog_src:
                for lib in EXT_FLAGS[stem][1]:
                    if lib not in extra_libs:
                        extra_libs.append(lib)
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
    ap.add_argument("--no-cache", action="store_true", help="disable persistent rt/split/oracle caches")
    ap.add_argument("--cache-dir", default=None, help="override persistent cache directory")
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
    cache_root: Path | None = (
        None
        if args.no_cache
        else (Path(args.cache_dir).expanduser().resolve() if args.cache_dir else hc.default_cache_root())
    )
    py_fp = hc.python_fingerprint(sys.executable) if cache_root is not None else ""
    work = Path(args.keep).resolve() if args.keep else Path(tempfile.mkdtemp(prefix="portable_native_"))
    with pc.rt.managed_work_dir(work, keep=bool(args.keep), stop_event=stop_event):
        work.mkdir(parents=True, exist_ok=True)
        rt_obj, rt_err, _rt_hit = hc.build_strict_rt_archive(
            cc=args.cc,
            cflags=FLAGS,
            runtime_dir=ROOT / "runtime",
            work_dir=work,
            jobs=max(1, args.jobs),
            timeout=args.timeout,
            max_rss=args.max_mem_mb * 1024 ** 2,
            max_out=64 * 1024 ** 2,
            cache_root=cache_root,
            keep_objs=bool(args.keep),
            stop_event=stop_event,
            ext_flags=EXT_FLAGS,
        )
        if rt_err or rt_obj is None:
            print(rt_err or "failed to build runtime archive")
            return 1
        split_key: str | None = None
        if args.monolithic:
            split_cache = None
            strict_cc = None
        else:
            if cache_root is not None:
                split_key = hc.split_cache_key(canopy, ROOT / "runtime", args.cc, FLAGS)
                split_cache = cache_root / "split" / split_key
            else:
                split_cache = work / "split_cache"
            strict_cc = hc.ensure_strict_cc_wrapper(split_cache, args.cc, FLAGS)
        jobs_n = max(1, args.jobs)
        if split_cache is not None:
            large_sem: hc.SplitGate | threading.Semaphore = hc.SplitGate(split_cache, jobs_n)
            split_threads = large_sem.threads_per_build
        else:
            large_sem = threading.Semaphore(max(1, min(4, jobs_n // 2)) if jobs_n >= 2 else 1)
            split_threads = max(1, jobs_n)
        split_bytes = max(0, args.split_kb) * 1024
        items = pc.collect(args.groups, args.k)
        direct_map = {
            it.ident: (
                (not args.monolithic)
                and (split_bytes == 0 or hc.predict_split_candidate(it.path, is_multi=it.ident.startswith("multi_")))
            )
            for it in items
        }
        # LPT scheduling: run split-TU / stdlib programs first so they never create a tail at the end.
        items.sort(key=lambda it: (0 if direct_map[it.ident] else 1, it.ident))

        def process_item(it: pc.Item) -> tuple[pc.Item, bool, str, bool]:
            if stop_event.is_set():
                return it, False, "", False
            item_dir = work / it.ident
            try:
                if not _prepare_oracle(it, work, cache_root=cache_root, py_fp=py_fp) or stop_event.is_set():
                    return it, False, "", False
                err, used_split = build_and_run(
                    args.cc,
                    rt_obj,
                    it,
                    canopy=canopy,
                    strict_cc=strict_cc,
                    split_cache=split_cache,
                    cache_root=cache_root,
                    split_bytes=split_bytes,
                    direct_split=direct_map[it.ident],
                    monolithic=args.monolithic,
                    compile_timeout=args.timeout,
                    max_mem_mb=args.max_mem_mb,
                    large_sem=large_sem,
                    split_threads=split_threads,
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

        if cache_root is not None:
            hc.prune_all_caches(cache_root, active_split_key=split_key, active_rt_archive=rt_obj)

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
