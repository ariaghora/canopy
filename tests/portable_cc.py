#!/usr/bin/env python3
"""Build the C that canopy emits for the test programs with a second C compiler, in Docker, and compare with python3.  Standard library only.

    python3 tests/portable_cc.py --compiler gcc|tcc [--canopy PATH] [--groups run dynamic codon_gap warnings multi] [-k SUBSTR] [--batch 60]

  gcc  the `gcc:14` image: -std=c11 -pedantic-errors -Wall -Wextra -Werror -O2 -lm (the Linux GCC 14 check of docs/STATUS.md, now with -pedantic-errors)
  tcc  TinyCC (image canopy-tcc:1, built on first use from debian:stable-slim): a compiler without the GNU extensions (no builtin functions,
       no 128-bit integer type, no statement expressions), so any extension left in the runtime or in the emitted C is a compile error.

The host emits the C (`canopy FILE --emit-c`) and runs python3 (PYTHONHASHSEED=0) as the oracle; each batch of programs is built and run in one
container (`docker run --rm --memory=2g --pids-limit=256`, `timeout 30` per program, `ulimit -f`); stdout and the exit code must equal python3's.
Programs that must be rejected (`# expect-error`) are skipped.  Every host process runs through tests/limits.py.  Exit 0 when every emitted program
compiled and matched.  The runtime is compiled once per container with the same flags.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import shlex
import shutil
import signal
import sys
import tempfile
import threading
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
import limits  # noqa: E402
import run_tests as rt  # noqa: E402

TCC_DOCKERFILE = ("FROM debian:stable-slim\n"
                  "RUN apt-get update && apt-get install -y --no-install-recommends tcc libc6-dev && rm -rf /var/lib/apt/lists/*\n")
COMPILERS = {
    "gcc": {
        "image": "gcc:14",
        "cc": "gcc",
        "flags": "-std=c11 -pedantic-errors -Wall -Wextra -Werror -O2",
        "rt_defs": ("-DCANOPY_WITH_SQLITE3 -DCANOPY_WITH_PYEXPAT -DCANOPY_WITH_ZLIB "
                    "-DCANOPY_WITH_BZ2 -DCANOPY_WITH_LZMA -DCANOPY_WITH_SSL -DCANOPY_WITH_HASHLIB -DCANOPY_WITH_CTYPES"),
        "libs": "-lm -lpthread -ldl -lsqlite3 -lexpat -lz -lbz2 -llzma -lssl -lcrypto -lffi",
        "dockerfile": "",
    },
    "tcc": {
        "image": "canopy-tcc:1",
        "cc": "tcc",
        "flags": "-Wall",
        "rt_defs": "",
        "libs": "-lm",
        "dockerfile": TCC_DOCKERFILE,
    },
}
GROUP_DIRS = {"run": "run", "dynamic": "dynamic", "codon_gap": "codon_gap", "warnings": "warnings"}


def run(argv: list[str], timeout: float, cwd: Path | None = None, rss_mb: int = 2048) -> limits.Limited:
    return limits.run_limited(argv, timeout, cwd=cwd, max_rss=rss_mb * 1024 ** 2, max_out=64 * 1024 ** 2)


class Item:
    def __init__(self, ident: str, path: Path, cwd: Path) -> None:
        self.ident, self.path, self.cwd = ident, path, cwd
        self.args = rt.read_args(path)
        self.flags: list[str] = []
        self.dir: Path | None = None
        self.exp_out = b""
        self.exp_rc: int | None = 0
        self.exp_err = b""
        self.note = ""


def collect(groups: list[str], pick: list[str]) -> list[Item]:
    items: list[Item] = []
    for g in groups:
        if g == "multi":
            items += [Item(f"multi_{f.parent.name}", f, f.parent) for f in sorted((HERE / "multi").glob("*/main.py"))]
        else:
            items += [Item(f"{g}_{f.stem}", f, f.parent) for f in sorted((HERE / GROUP_DIRS[g]).glob("*.py"))]
    return [i for i in items if not pick or any(k in i.ident for k in pick)]


def prepare(canopy: Path, it: Item, work: Path) -> Item:
    """Oracle run and C emission on the host; fills the item directory."""
    hdrs = rt.read_run_headers(it.path)
    if hdrs.expect_error:
        it.note = "skipped (expected compile error)"
        return it
    it.flags = list(hdrs.flags)
    d = work / it.ident
    d.mkdir(parents=True, exist_ok=True)
    exp = run(["env", "PYTHONHASHSEED=0", sys.executable, "-X", "utf8", "-B", str(it.path), *it.args], 60, cwd=it.cwd)
    if exp.rc is None or exp.rc < 0:
        reason = f"[{exp.limit}]" if exp.limit else f"rc {exp.rc}"
        it.note = f"the python3 oracle run failed ({reason})"
        return it
    it.exp_out, it.exp_rc, it.exp_err = exp.out, exp.rc, exp.err
    p = run([str(canopy), str(it.path), "--emit-c", str(d / "prog.c"), *hdrs.flags], 120)
    if p.rc != 0 or not (d / "prog.c").is_file():
        detail = f"[{p.limit}]" if p.limit else p.err.decode("utf-8", "replace").strip().split("\n")[-1][:200]
        it.note = "canopy did not emit C: " + detail
        return it
    (d / "cmd.sh").write_text("exec ./bin " + shlex.join(it.args) + "\n", encoding="utf-8")
    it.dir = d
    return it


def batch_script(cc: str, flags: str, rt_defs: str, libs: str, n: int, idents: list[str]) -> str:
    return (f"cd /w\n{cc} {flags} {rt_defs} -I/rt -c /rt/rt.c -o /w/rt_{n}.o 2> /w/rt_{n}.err || {{ echo failed > /w/rt_{n}.fail; exit 0; }}\n"
            f"for d in {' '.join(idents)}; do\n  cd /w/$d\n"
            f"  if {cc} {flags} -I/rt prog.c /w/rt_{n}.o {libs} -o bin 2> cc.err; then\n"
            f"    ( ulimit -f 65536; timeout 60 sh ./cmd.sh > out 2> err; echo $? > rc )\n"
            f"  else echo failed > cc.fail; fi\n  cd /w\ndone\n")


def ensure_image(name: str, spec: dict[str, str]) -> str:
    if run(["docker", "image", "inspect", name], 60).rc == 0:
        return ""
    if not spec["dockerfile"]:
        r = run(["docker", "pull", name], 900)
        return "" if r.rc == 0 else f"docker pull {name} failed: {r.err.decode('utf-8', 'replace')[-500:]}"
    with rt.managed_work_dir(Path(tempfile.mkdtemp(prefix="canopy_img_")), keep=False) as ctx:
        (ctx / "Dockerfile").write_text(spec["dockerfile"], encoding="utf-8")
        r = run(["docker", "build", "-t", name, str(ctx)], 900)
    return "" if r.rc == 0 else f"docker build {name} failed: {r.err.decode('utf-8', 'replace')[-800:]}"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--compiler", choices=sorted(COMPILERS), required=True)
    ap.add_argument("--canopy", default=str(ROOT / "canopy"))
    ap.add_argument("--groups", nargs="+", default=["run", "dynamic", "codon_gap", "warnings", "multi"], choices=[*GROUP_DIRS, "multi"])
    ap.add_argument("-k", action="append", default=[], metavar="SUBSTR")
    ap.add_argument("--batch", type=int, default=60)
    ap.add_argument("-j", "--jobs", type=int, default=4)
    ap.add_argument("--keep", metavar="DIR")
    ap.add_argument("--show", type=int, default=12)
    args = ap.parse_args()
    spec = COMPILERS[args.compiler]
    canopy = Path(args.canopy).resolve()
    if not canopy.is_file():
        print(f"error: compiler not found: {canopy}")
        return 2
    err = ensure_image(spec["image"], spec)
    if err:
        print(err)
        return 2
    ver = run(["docker", "run", "--rm", spec["image"], spec["cc"], "-v" if args.compiler == "tcc" else "--version"], 120)
    print("compiler:", (ver.out + ver.err).decode("utf-8", "replace").strip().split("\n")[0])
    stop_event = threading.Event()
    work = Path(args.keep).resolve() if args.keep else Path(tempfile.mkdtemp(prefix="portable_cc_"))
    with rt.managed_work_dir(work, keep=bool(args.keep), stop_event=stop_event):
        work.mkdir(parents=True, exist_ok=True)
        items = collect(args.groups, args.k)
        chunk_size = max(1, args.batch)
        chunks = [items[k:k + chunk_size] for k in range(0, len(items), chunk_size)]
        prep_workers = max(1, args.jobs if len(chunks) <= 1 else (args.jobs + 1) // 2)

        def do_chunk(n: int, chunk: list[Item]) -> tuple[list[Item], list[Item], int, int, list[str]]:
            if stop_event.is_set():
                return [], [], 0, 0, []
            try:
                def prep_one(it: Item) -> Item:
                    if stop_event.is_set():
                        return it
                    return prepare(canopy, it, work)

                pex = concurrent.futures.ThreadPoolExecutor(max_workers=prep_workers)
                pfuts: list[concurrent.futures.Future[Item]] = []
                try:
                    pfuts = [pex.submit(prep_one, it) for it in chunk]
                    prepped = [f.result() for f in pfuts]
                except BaseException:
                    pex.shutdown(wait=False, cancel_futures=True)
                    raise
                else:
                    pex.shutdown(wait=True)
                ready_chunk = [i for i in prepped if i.dir is not None]
                skipped_chunk = [i for i in prepped if i.dir is None]
                if not ready_chunk or stop_event.is_set():
                    return ready_chunk, skipped_chunk, 0, 0, []
                ids = [i.ident for i in ready_chunk]
                (work / f"batch_{n}.sh").write_text(
                    batch_script(spec["cc"], spec["flags"], spec["rt_defs"], spec["libs"], n, ids), encoding="utf-8")
                run(["docker", "run", "--rm", "--memory=4g", "--pids-limit=256", "-v", f"{work}:/w", "-v", f"{ROOT / 'runtime'}:/rt:ro", spec["image"],
                     "sh", f"/w/batch_{n}.sh"], 1800)
                compiled_n = matched_n = 0
                failures_n: list[str] = []
                if (work / f"rt_{n}.fail").exists():
                    failures_n.append(f"runtime/rt.c did not compile in batch {n}:\n" + (work / f"rt_{n}.err").read_text(errors="replace")[:1500])
                    return ready_chunk, skipped_chunk, compiled_n, matched_n, failures_n
                for it in ready_chunk:
                    assert it.dir is not None
                    if (it.dir / "cc.fail").exists():
                        failures_n.append(f"COMPILE {it.ident}:\n" + (it.dir / "cc.err").read_text(errors="replace")[:600])
                        continue
                    compiled_n += 1
                    rc_file = it.dir / "rc"
                    got_rc = int(rc_file.read_text().strip()) if rc_file.exists() else None
                    got_out = (it.dir / "out").read_bytes() if (it.dir / "out").exists() else b""
                    got_err = (it.dir / "err").read_bytes() if (it.dir / "err").exists() else b""
                    err_problem = rt.stderr_problem(it.exp_rc, it.exp_err, got_err)
                    if got_rc == it.exp_rc and got_out == it.exp_out and not err_problem:
                        matched_n += 1
                    else:
                        failures_n.append(
                            f"DIFFERS {it.ident}: exit python3 {it.exp_rc}, binary {got_rc}; stdout {'equal' if got_out == it.exp_out else 'differs'}"
                            + (f"; {err_problem}" if err_problem else "")
                        )
                return ready_chunk, skipped_chunk, compiled_n, matched_n, failures_n
            finally:
                if not args.keep:
                    for it in chunk:
                        shutil.rmtree(it.dir or (work / it.ident), ignore_errors=True)
                    for fname in (f"batch_{n}.sh", f"rt_{n}.o", f"rt_{n}.err", f"rt_{n}.fail"):
                        (work / fname).unlink(missing_ok=True)

        ex = concurrent.futures.ThreadPoolExecutor(max_workers=2)
        futs: list[concurrent.futures.Future[tuple[list[Item], list[Item], int, int, list[str]]]] = []
        try:
            futs = [ex.submit(do_chunk, n, ch) for n, ch in enumerate(chunks)]
            chunk_results = [f.result() for f in futs]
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

        ready: list[Item] = []
        skipped: list[Item] = []
        compiled = matched = 0
        failures: list[str] = []
        for r_ch, s_ch, c_n, m_n, f_n in chunk_results:
            ready.extend(r_ch)
            skipped.extend(s_ch)
            compiled += c_n
            matched += m_n
            failures.extend(f_n)
        for f in failures[:args.show]:
            print(f)
        print("=" * 60)
        print(f"{args.compiler} ({spec['image']}): {len(items)} programs, {len(ready)} emitted, {len(skipped)} skipped, "
              f"{compiled} compiled, {matched} match python3 (stdout and exit code), {len(ready) - compiled} compile failures, {compiled - matched} mismatches")
        for it in skipped[:5]:
            print(f"  skipped {it.ident}: {it.note}")
        return 0 if ready and matched == len(ready) else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(128 + signal.SIGINT)
