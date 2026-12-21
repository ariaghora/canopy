#!/usr/bin/env python3
"""Shared persistent caching, race-free locking, and strict-C11 runtime builder for Canopy test harnesses.

Standard library only. Used by both `tests/run_tests.py` and `tests/portable_native.py` so strict
runtime archives, split-TU object caches, mypy caches, and deterministic CPython oracle outputs are
shared across runs with sound SHA-256 invalidation and a strict 512 MiB total disk cap.
"""
from __future__ import annotations

import ast
import base64
import concurrent.futures
import contextlib
import hashlib
import io
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import sysconfig
import tempfile
import threading
import time
import tokenize
import warnings as py_warnings
from pathlib import Path
from typing import Callable, Iterator

try:
    import fcntl as _fcntl
except ImportError:  # pragma: no cover - non-POSIX fallback
    _fcntl = None  # type: ignore[assignment]

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import limits  # noqa: E402

# Strict total persistent cache budget: 384 + 64 + 32 + 32 = 512 MiB.
MAX_SPLIT_BYTES = 384 * 1024 * 1024
MAX_RT_BYTES = 64 * 1024 * 1024
MAX_MYPY_BYTES = 32 * 1024 * 1024
MAX_ORACLE_BYTES = 32 * 1024 * 1024
PRUNE_GRACE_SECONDS = 120.0

EXT_UNITS: dict[str, tuple[str, str, str, list[str], str]] = {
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

_EXT_PKG_LOCK = threading.Lock()
_EXT_PKG_CACHE: dict[tuple[str, tuple[str, ...], str], tuple[list[str], list[str]]] = {}


def resolve_ext_pkg(pkg_name: str, fallback_libs: list[str], homebrew_pkg: str = "") -> tuple[list[str], list[str]]:
    """Resolve pkg-config / Homebrew cflags and libs for an optional external C library (memoized in-process)."""
    key = (pkg_name, tuple(fallback_libs), homebrew_pkg)
    with _EXT_PKG_LOCK:
        cached = _EXT_PKG_CACHE.get(key)
        if cached is not None:
            return list(cached[0]), list(cached[1])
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
    with _EXT_PKG_LOCK:
        _EXT_PKG_CACHE[key] = (list(cflags), list(libs))
    return cflags, libs


def resolve_all_ext_flags() -> dict[str, tuple[list[str], list[str]]]:
    return {stem: resolve_ext_pkg(pkg, fb, hb) for stem, (_, _, pkg, fb, hb) in EXT_UNITS.items()}


def default_cache_root() -> Path:
    """Persistent cache root: $CANOPY_TEST_CACHE_DIR, else platform user cache dir, else per-user temp cache."""
    env = os.environ.get("CANOPY_TEST_CACHE_DIR", "").strip()
    if env:
        return Path(env).expanduser().resolve()
    candidates: list[Path] = []
    if sys.platform == "darwin":
        candidates.append(Path.home() / "Library" / "Caches" / "canopy-tests")
        candidates.append(Path.home() / ".cache" / "canopy-tests")
    else:
        xdg = os.environ.get("XDG_CACHE_HOME", "").strip()
        if xdg:
            candidates.append(Path(xdg).expanduser() / "canopy-tests")
        candidates.append(Path.home() / ".cache" / "canopy-tests")
    uid = os.getuid() if hasattr(os, "getuid") else 0
    candidates.append(Path(tempfile.gettempdir()) / f"canopy-test-cache-{uid}")
    for cand in candidates:
        try:
            cand.mkdir(parents=True, exist_ok=True)
            probe = cand / f".probe.{os.getpid()}.{os.urandom(4).hex()}"
            probe.write_bytes(b"ok")
            probe.unlink(missing_ok=True)
            return cand.resolve()
        except OSError:
            continue
    return candidates[-1].resolve()


def _hash_field(h: hashlib._Hash, value: str | bytes) -> None:
    raw = value.encode("utf-8", "surrogateescape") if isinstance(value, str) else value
    h.update(f"{len(raw)}:".encode("ascii"))
    h.update(raw)
    h.update(b"\n")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def hash_runtime_dir(runtime_dir: Path) -> str:
    """SHA-256 over every .c/.h/.inc file in `runtime_dir` (sorted by name)."""
    h = hashlib.sha256()
    _hash_field(h, "runtime-dir-v1")
    files = sorted(p for p in runtime_dir.iterdir() if p.is_file() and p.suffix in (".c", ".h", ".inc"))
    for p in files:
        _hash_field(h, p.name)
        _hash_field(h, p.read_bytes())
    return h.hexdigest()


def cc_fingerprint(cc: str) -> str:
    """Stable SHA-256 fingerprint of a C compiler executable, version, target, and toolchain env."""
    h = hashlib.sha256()
    _hash_field(h, "cc-fp-v1")
    resolved = shutil.which(cc) or cc
    _hash_field(h, resolved)
    try:
        st = Path(resolved).resolve().stat()
        _hash_field(h, str(Path(resolved).resolve()))
        _hash_field(h, f"{st.st_size}:{st.st_mtime_ns}")
    except OSError:
        pass
    for flag in ("--version", "-dumpmachine"):
        try:
            r = subprocess.run([cc, flag], capture_output=True, timeout=15)
            _hash_field(h, r.stdout + r.stderr)
        except (OSError, subprocess.TimeoutExpired):
            _hash_field(h, "")
    for env_k in ("SDKROOT", "CPATH", "C_INCLUDE_PATH", "LIBRARY_PATH", "MACOSX_DEPLOYMENT_TARGET", "DEVELOPER_DIR"):
        _hash_field(h, f"{env_k}={os.environ.get(env_k, '')}")
    return h.hexdigest()


def python_fingerprint(python_exe: str) -> str:
    h = hashlib.sha256()
    _hash_field(h, "py-fp-v1")
    resolved = shutil.which(python_exe) or python_exe
    try:
        rp = str(Path(resolved).resolve())
        st = Path(rp).stat()
        _hash_field(h, f"{rp}:{st.st_size}:{st.st_mtime_ns}")
    except OSError:
        _hash_field(h, resolved)
    try:
        r = subprocess.run([python_exe, "--version"], capture_output=True, timeout=15)
        _hash_field(h, r.stdout + r.stderr)
    except (OSError, subprocess.TimeoutExpired):
        _hash_field(h, "")
    return h.hexdigest()


def split_cache_key(canopy: Path, runtime_dir: Path, cc: str, cflags: list[str]) -> str:
    h = hashlib.sha256()
    _hash_field(h, "split-cache-v1")
    _hash_field(h, sha256_file(canopy))
    _hash_field(h, hash_runtime_dir(runtime_dir))
    _hash_field(h, cc_fingerprint(cc))
    for fl in cflags:
        _hash_field(h, fl)
    return h.hexdigest()[:32]


def rt_archive_key(
    runtime_dir: Path,
    cc: str,
    cflags: list[str],
    ext_flags: dict[str, tuple[list[str], list[str]]],
) -> str:
    h = hashlib.sha256()
    _hash_field(h, "rt-archive-v1")
    _hash_field(h, hash_runtime_dir(runtime_dir))
    _hash_field(h, cc_fingerprint(cc))
    for fl in cflags:
        _hash_field(h, fl)
    for stem in sorted(EXT_UNITS):
        cf, _ = ext_flags.get(stem, ([], []))
        _hash_field(h, f"{stem}={' '.join(cf)}")
    return h.hexdigest()[:32]


def mypy_cache_key(mypy_cmd: list[str], python_exe: str) -> str:
    h = hashlib.sha256()
    _hash_field(h, "mypy-cache-v1")
    _hash_field(h, " ".join(mypy_cmd))
    try:
        r = subprocess.run([*mypy_cmd, "--version"], capture_output=True, timeout=15)
        _hash_field(h, r.stdout + r.stderr)
    except (OSError, subprocess.TimeoutExpired):
        _hash_field(h, "")
    _hash_field(h, python_fingerprint(python_exe))
    return h.hexdigest()[:32]


def ensure_strict_cc_wrapper(directory: Path, cc: str, cflags: list[str]) -> Path:
    """Create or reuse a stable-path POSIX wrapper that enforces `cflags` on -c and c-header compiles.

    Keeping the wrapper path, bytes, and mtime unchanged across runs ensures Canopy's internal
    compiler fingerprint hits the persistent split-TU object cache on every warm run.
    """
    directory.mkdir(parents=True, exist_ok=True)
    wrapper = directory / "strict_cc.sh"
    cc_q = shlex.quote(cc)
    flags_q = " ".join(shlex.quote(f) for f in cflags)
    content = (
        "#!/bin/sh\n"
        'for a in "$@"; do\n'
        '  if [ "$a" = "-c" ] || [ "$a" = "c-header" ]; then\n'
        f'    exec {cc_q} "$@" {flags_q}\n'
        "  fi\n"
        "done\n"
        f'exec {cc_q} "$@"\n'
    )
    try:
        if wrapper.is_file() and wrapper.read_text(encoding="utf-8") == content and os.access(wrapper, os.X_OK):
            return wrapper
    except OSError:
        pass
    tmp = directory / f".tmp-strict-cc.{os.getpid()}.{threading.get_ident()}.{os.urandom(4).hex()}"
    tmp.write_text(content, encoding="utf-8")
    tmp.chmod(0o755)
    os.replace(tmp, wrapper)
    return wrapper


def _touch_if_stale(path: Path, min_age_s: float = 30.0) -> None:
    try:
        st = path.stat()
        if time.time() - st.st_mtime >= min_age_s:
            os.utime(path, None)
    except OSError:
        pass


@contextlib.contextmanager
def shared_split_lock(cache_root: Path | None) -> Iterator[None]:
    """Acquire a shared flock during split-TU builds so end-of-run cache pruning never races active linkers."""
    if cache_root is None or _fcntl is None:
        yield
        return
    cache_root.mkdir(parents=True, exist_ok=True)
    lock_path = cache_root / "split.lock"
    fd = os.open(str(lock_path), os.O_CREAT | os.O_RDWR, 0o644)
    try:
        _fcntl.flock(fd, _fcntl.LOCK_SH)
        try:
            yield
        finally:
            _fcntl.flock(fd, _fcntl.LOCK_UN)
    finally:
        os.close(fd)


class SplitGate:
    """Adaptive concurrency gate for split-TU `canopy` driver builds.

    Each cold split-TU invocation spawns up to `os.cpu_count()` clang processes internally
    (75 runtime TUs + PCH + shared stdlib TUs). Running multiple cold split builds concurrently
    causes heavy CPU oversubscription and duplicates identical runtime/stdlib compiles.

    - Cold split cache (no `pch-*.pch` present at startup): serialize split builds (`slots = 1`)
      so the first build warms runtime + PCH + core stdlib once at full internal core speed,
      leaving the remaining harness workers free for monolithic/chain/oracle/lexer tests.
    - Warm split cache (`pch-*.pch` already present): each build is mostly cache hits + linking
      (~0.25s, 0-1 TU compiles), so run up to `min(4, max(1, jobs // 2))` concurrently.
    """

    def __init__(self, split_cache_dir: Path, jobs: int) -> None:
        self.warm_at_start: bool = (
            split_cache_dir.is_dir() and any(split_cache_dir.glob("pch-*.pch"))
        )
        if self.warm_at_start:
            self.slots = max(1, min(4, jobs // 2)) if jobs >= 2 else 1
            self.threads_per_build = 1 if self.slots > 1 else max(1, min(4, jobs))
        else:
            self.slots = 1
            self.threads_per_build = max(1, min(4, jobs))
        self._sem = threading.Semaphore(self.slots)

    def __enter__(self) -> SplitGate:
        self._sem.acquire()
        return self

    def __exit__(self, exc_type: object, exc: object, tb: object) -> None:
        self._sem.release()


@contextlib.contextmanager
def shared_mypy_lock(cache_root: Path | None) -> Iterator[None]:
    """Acquire a shared flock while mypy runs so concurrent end-of-run pruning never races mypy."""
    if cache_root is None or _fcntl is None:
        yield
        return
    cache_root.mkdir(parents=True, exist_ok=True)
    lock_path = cache_root / "mypy.lock"
    fd = os.open(str(lock_path), os.O_CREAT | os.O_RDWR, 0o644)
    try:
        _fcntl.flock(fd, _fcntl.LOCK_SH)
        try:
            yield
        finally:
            _fcntl.flock(fd, _fcntl.LOCK_UN)
    finally:
        os.close(fd)


@contextlib.contextmanager
def try_exclusive_lock(lock_path: Path) -> Iterator[bool]:
    """Attempt a non-blocking exclusive flock; yields True if acquired, False if held elsewhere."""
    if _fcntl is None:
        yield True
        return
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(str(lock_path), os.O_CREAT | os.O_RDWR, 0o644)
    acquired = False
    try:
        try:
            _fcntl.flock(fd, _fcntl.LOCK_EX | _fcntl.LOCK_NB)
            acquired = True
        except OSError:
            acquired = False
        yield acquired
    finally:
        if acquired:
            try:
                _fcntl.flock(fd, _fcntl.LOCK_UN)
            except OSError:
                pass
        os.close(fd)


def _dir_size(path: Path) -> int:
    total = 0
    for root, _dirs, files in os.walk(path):
        for fn in files:
            try:
                total += os.stat(os.path.join(root, fn)).st_size
            except OSError:
                pass
    return total


def _prune_files_lru(
    directory: Path,
    max_bytes: int,
    *,
    predicate: Callable[[Path], bool] | None = None,
    keep_paths: set[Path] | None = None,
    grace_seconds: float = 0.0,
) -> None:
    if not directory.is_dir():
        return
    now = time.time()
    keep = {p.resolve() for p in (keep_paths or set())}
    entries: list[tuple[float, int, Path]] = []
    total = 0
    for root, _dirs, files in os.walk(directory):
        for fn in files:
            p = Path(root) / fn
            if fn.startswith(".tmp-"):
                try:
                    if now - p.stat().st_mtime > 3600.0:
                        p.unlink(missing_ok=True)
                except OSError:
                    pass
                continue
            try:
                st = p.stat()
            except OSError:
                continue
            total += st.st_size
            if predicate is None or predicate(p):
                entries.append((st.st_mtime, st.st_size, p))
    if total <= max_bytes:
        return
    entries.sort(key=lambda x: x[0])
    for mtime, sz, p in entries:
        if total <= max_bytes:
            break
        try:
            if p.resolve() in keep:
                continue
        except OSError:
            pass
        if grace_seconds > 0.0 and (now - mtime) < grace_seconds:
            continue
        try:
            p.unlink()
            total -= sz
        except OSError:
            pass


def prune_all_caches(
    cache_root: Path | None,
    *,
    active_split_key: str | None = None,
    active_rt_archive: Path | None = None,
    active_mypy_key: str | None = None,
) -> None:
    """Enforce strict disk caps (<= 512 MiB total) without racing active concurrent builds."""
    if cache_root is None or not cache_root.is_dir():
        return
    # 1. Split cache (<= 384 MiB) under non-blocking exclusive split.lock.
    with try_exclusive_lock(cache_root / "split.lock") as locked:
        if locked:
            split_base = cache_root / "split"
            if split_base.is_dir():
                now = time.time()
                subdirs: list[tuple[float, int, Path]] = []
                total_split = 0
                for child in split_base.iterdir():
                    if not child.is_dir():
                        continue
                    sz = _dir_size(child)
                    total_split += sz
                    try:
                        mt = child.stat().st_mtime
                    except OSError:
                        mt = 0.0
                    subdirs.append((mt, sz, child))
                # First evict inactive key directories (oldest first) if over cap.
                if total_split > MAX_SPLIT_BYTES:
                    subdirs.sort(key=lambda x: x[0])
                    for mt, sz, child in subdirs:
                        if total_split <= MAX_SPLIT_BYTES:
                            break
                        if child.name == active_split_key:
                            continue
                        shutil.rmtree(child, ignore_errors=True)
                        total_split -= sz
                # Next, if still over cap, LRU-prune tu-*.o in the active split directory.
                if total_split > MAX_SPLIT_BYTES and active_split_key:
                    active_dir = split_base / active_split_key
                    if active_dir.is_dir():
                        other_bytes = max(0, total_split - _dir_size(active_dir))
                        budget_for_active = max(64 * 1024 * 1024, MAX_SPLIT_BYTES - other_bytes)
                        _prune_files_lru(
                            active_dir,
                            budget_for_active,
                            predicate=lambda p: p.name.startswith("tu-") and p.suffix == ".o",
                            grace_seconds=0.0,
                        )
    # 2. Runtime archive cache (<= 64 MiB).
    with try_exclusive_lock(cache_root / "rt.lock") as locked:
        if locked:
            keep = {active_rt_archive} if active_rt_archive is not None else set()
            _prune_files_lru(
                cache_root / "rt",
                MAX_RT_BYTES,
                predicate=lambda p: p.suffix == ".a",
                keep_paths=keep,
                grace_seconds=0.0,
            )
    # 3. Mypy cache (<= 32 MiB) - evict inactive key dirs oldest-first.
    with try_exclusive_lock(cache_root / "mypy.lock") as locked:
        mypy_base = cache_root / "mypy"
        if locked and mypy_base.is_dir():
            dirs: list[tuple[float, int, Path]] = []
            total_mypy = 0
            for child in mypy_base.iterdir():
                if not child.is_dir():
                    continue
                sz = _dir_size(child)
                total_mypy += sz
                try:
                    mt = child.stat().st_mtime
                except OSError:
                    mt = 0.0
                dirs.append((mt, sz, child))
            if total_mypy > MAX_MYPY_BYTES:
                dirs.sort(key=lambda x: x[0])
                for mt, sz, child in dirs:
                    if total_mypy <= MAX_MYPY_BYTES:
                        break
                    if child.name == active_mypy_key:
                        continue
                    shutil.rmtree(child, ignore_errors=True)
                    total_mypy -= sz
    # 4. Oracle cache (<= 32 MiB).
    with try_exclusive_lock(cache_root / "oracle.lock") as locked:
        if locked:
            _prune_files_lru(
                cache_root / "oracle",
                MAX_ORACLE_BYTES,
                predicate=lambda p: p.suffix == ".json",
                grace_seconds=0.0,
            )


def cache_total_bytes(cache_root: Path | None) -> int:
    if cache_root is None or not cache_root.is_dir():
        return 0
    return _dir_size(cache_root)


def _format_limited_error(res: limits.Limited) -> str:
    err = res.err.decode("utf-8", "replace").strip()
    if res.limit:
        peak_mb = res.peak_rss / (1024 * 1024)
        extra = f": {err[:400]}" if err else ""
        return f"[{res.limit}] (peak {peak_mb:.1f} MiB){extra}"
    return err[:800] if err else f"exit code {res.rc}"


def build_strict_rt_archive(
    *,
    cc: str,
    cflags: list[str],
    runtime_dir: Path,
    work_dir: Path,
    jobs: int,
    timeout: float = 120.0,
    max_rss: int = limits.DEFAULT_RSS,
    max_out: int = limits.DEFAULT_OUT,
    cache_root: Path | None = None,
    keep_objs: bool = False,
    stop_event: threading.Event | None = None,
    ext_flags: dict[str, tuple[list[str], list[str]]] | None = None,
) -> tuple[Path | None, str, bool]:
    """Validate runtime/rt.c (base + EXT_UNITS) and strictly compile all runtime/rt_*.c into libcanopy_rt.a.

    Returns (archive_path, error_message, cache_hit). When `cache_root` is provided, reuses an intact
    SHA-256-verified archive keyed by (runtime/*, cc fingerprint, cflags, ext cflags).
    """
    rt_c = runtime_dir / "rt.c"
    if not rt_c.is_file():
        return None, f"{rt_c} does not exist", False
    ef = ext_flags if ext_flags is not None else resolve_all_ext_flags()
    key = rt_archive_key(runtime_dir, cc, cflags, ef) if cache_root is not None else ""
    rt_cache_dir = (cache_root / "rt") if cache_root is not None else None
    if rt_cache_dir is not None and rt_cache_dir.is_dir():
        prefix = f"libcanopy_rt-{key}-"
        for cand in rt_cache_dir.glob(f"{prefix}*.a"):
            want_sha = cand.stem[len(prefix):]
            if len(want_sha) == 64:
                try:
                    if sha256_file(cand) == want_sha:
                        _touch_if_stale(cand)
                        return cand, "", True
                    cand.unlink(missing_ok=True)
                except OSError:
                    continue

    def run_cmd(argv: list[str], t: float) -> limits.Limited:
        return limits.run_limited(argv, t, max_rss=max_rss, max_out=max_out)

    ext_defines = [f"-D{macro}" for (_, macro, _, _, _) in EXT_UNITS.values()]
    ext_cflags = [flag for (cf, _) in ef.values() for flag in cf]
    rt_srcs = sorted(runtime_dir.glob("rt_*.c"))
    if not rt_srcs:
        return None, f"no rt_*.c units found in {runtime_dir}", False

    obj_dir = work_dir / "rt_objs"
    obj_dir.mkdir(parents=True, exist_ok=True)

    def do_syntax_base() -> tuple[str, Path | None, limits.Limited]:
        if stop_event is not None and stop_event.is_set():
            return "rt.c", None, limits.Limited(0, b"", b"")
        r = run_cmd([cc, *cflags, f"-I{runtime_dir}", "-fsyntax-only", str(rt_c)], timeout)
        return "runtime/rt.c", None, r

    def do_syntax_ext() -> tuple[str, Path | None, limits.Limited]:
        if stop_event is not None and stop_event.is_set():
            return "rt.c (ext)", None, limits.Limited(0, b"", b"")
        r = run_cmd([cc, *cflags, *ext_defines, *ext_cflags, f"-I{runtime_dir}", "-fsyntax-only", str(rt_c)], timeout)
        return "runtime/rt.c (with ext units)", None, r

    def do_unit(src: Path) -> tuple[str, Path | None, limits.Limited]:
        obj = obj_dir / f"{src.stem}.o"
        if stop_event is not None and stop_event.is_set():
            return src.name, obj, limits.Limited(0, b"", b"")
        unit_cflags = ([f"-D{EXT_UNITS[src.stem][1]}"] + ef[src.stem][0]) if src.stem in EXT_UNITS else []
        r = run_cmd([cc, *cflags, *unit_cflags, f"-I{runtime_dir}", "-c", str(src), "-o", str(obj)], timeout)
        return f"runtime/{src.name}", obj, r

    rt_objs: list[Path] = []
    ex = concurrent.futures.ThreadPoolExecutor(max_workers=max(1, jobs))
    futs: list[concurrent.futures.Future[tuple[str, Path | None, limits.Limited]]] = []
    try:
        futs.append(ex.submit(do_syntax_base))
        futs.append(ex.submit(do_syntax_ext))
        for src in rt_srcs:
            futs.append(ex.submit(do_unit, src))
        for fut in futs:
            label, obj, res = fut.result()
            if res.rc != 0:
                if stop_event is not None:
                    stop_event.set()
                return None, f"{label} failed to compile with {' '.join(cflags)}:\n{_format_limited_error(res)}", False
            if obj is not None:
                rt_objs.append(obj)
    except BaseException:
        if stop_event is not None:
            stop_event.set()
        ex.shutdown(wait=False, cancel_futures=True)
        pending = [f for f in futs if not f.done()]
        _, not_done = concurrent.futures.wait(pending, timeout=3.0) if pending else (set(), set())
        if not not_done:
            ex.shutdown(wait=True)
        raise
    else:
        ex.shutdown(wait=True)

    if stop_event is not None and stop_event.is_set():
        return None, "interrupted", False

    rt_objs.sort(key=lambda p: p.name)
    archive = work_dir / "libcanopy_rt.a"
    ar = run_cmd(["ar", "rcs", str(archive), *(str(p) for p in rt_objs)], timeout)
    if not keep_objs:
        shutil.rmtree(obj_dir, ignore_errors=True)
    if ar.rc != 0 or not archive.is_file():
        return None, f"ar rcs failed:\n{_format_limited_error(ar)}", False

    if rt_cache_dir is not None:
        try:
            rt_cache_dir.mkdir(parents=True, exist_ok=True)
            digest = sha256_file(archive)
            final = rt_cache_dir / f"libcanopy_rt-{key}-{digest}.a"
            if not final.is_file():
                tmp = rt_cache_dir / f".tmp-rt-{key}-{os.getpid()}.{os.urandom(4).hex()}.a"
                shutil.copyfile(archive, tmp)
                os.replace(tmp, final)
            if not keep_objs:
                archive.unlink(missing_ok=True)
            return final, "", False
        except OSError:
            pass
    return archive, "", False


# Conservative blocklist for deterministic CPython oracle caching: any test referencing OS, IO,
# time, randomness, sys/env/argv, paths, networking, concurrency, reflection, or dynamic eval
# bypasses the oracle cache and always runs live against python3.
_ORACLE_NONDET_RE = re.compile(
    r"\b(?:time|datetime|random|secrets|uuid|os|posix|sys|subprocess|socket|ssl|http|urllib|"
    r"threading|_thread|multiprocessing|concurrent|asyncio|select|selectors|signal|tempfile|"
    r"pathlib|shutil|glob|fnmatch|sqlite3|ctypes|cffi|_cffi_backend|io|open|input|__file__|__name__|"
    r"id|hash|gc|weakref|inspect|importlib|pkgutil|zipimport|runpy|site|venv|sysconfig|"
    r"platform|locale|getpass|pwd|grp|stat|fcntl|termios|mmap|resource|logging|warnings|"
    r"faulthandler|tracemalloc|timeit|profile|cProfile|unittest|doctest|pdb|tarfile|zipfile|"
    r"gzip|bz2|lzma|zlib|pickle|marshal|shelve|dbm|csv|xml|email|html|ftplib|smtplib|poplib|"
    r"imaplib|wsgiref|xmlrpc|argparse|shlex|readline|curses|tty|pty|errno|atexit|"
    r"contextvars|env|environ|getpid|getcwd|listdir|walk|exists|mkdir|remove|unlink|rename|"
    r"eval|exec|compile|__import__|breakpoint)\b"
)


def is_oracle_cacheable(path: Path, *, is_multi: bool = False) -> bool:
    if is_multi:
        # Multi-file tests can emit sibling file paths in ImportError/tracebacks even without referencing
        # __file__, and there are only ~50 of them (~0.25s wall at -j 8). Always run them live.
        return False
    try:
        src = path.read_text(encoding="utf-8", errors="replace")
        try:
            tokens = [tok.string for tok in tokenize.generate_tokens(io.StringIO(src).readline)
                      if tok.type != tokenize.COMMENT]
            text_to_check = " ".join(tokens)
        except (tokenize.TokenError, IndentationError):
            text_to_check = src
        return not bool(_ORACLE_NONDET_RE.search(text_to_check))
    except OSError:
        return False


def oracle_cache_key(py_fp: str, path: Path, args: list[str], *, is_multi: bool = False) -> str:
    h = hashlib.sha256()
    _hash_field(h, "oracle-v1")
    _hash_field(h, py_fp)
    _hash_field(h, "PYTHONHASHSEED=0")
    for a in args:
        _hash_field(h, a)
    if is_multi:
        base = path.parent
        files = sorted(p for p in base.rglob("*") if p.is_file() and "__pycache__" not in p.parts)
        for p in files:
            _hash_field(h, str(p.relative_to(base)))
            _hash_field(h, p.read_bytes())
    else:
        _hash_field(h, path.name)
        _hash_field(h, path.read_bytes())
    return h.hexdigest()


def oracle_get(cache_root: Path | None, key: str) -> tuple[int, bytes, bytes] | None:
    if cache_root is None:
        return None
    entry = cache_root / "oracle" / key[:2] / f"{key}.json"
    if not entry.is_file():
        return None
    try:
        data = json.loads(entry.read_text(encoding="utf-8"))
        rc = int(data["rc"])
        out = base64.b64decode(data["out"])
        err = base64.b64decode(data["err"])
        _touch_if_stale(entry)
        return rc, out, err
    except (OSError, ValueError, KeyError, TypeError):
        entry.unlink(missing_ok=True)
        return None


def _output_mentions_path(out: bytes, err: bytes, path: Path | None) -> bool:
    if path is None:
        return False
    markers: set[bytes] = set()
    for p in (path, path.resolve()):
        for anc in (p, p.parent, p.parent.parent):
            s = str(anc)
            if len(s) > 1:
                markers.add(s.encode("utf-8", "surrogateescape"))
    for m in markers:
        if m in out or m in err:
            return True
    return False


def oracle_put(cache_root: Path | None, key: str, rc: int, out: bytes, err: bytes, *, path: Path | None = None) -> None:
    if cache_root is None or rc < 0:
        return
    if _output_mentions_path(out, err, path):
        return
    bucket = cache_root / "oracle" / key[:2]
    entry = bucket / f"{key}.json"
    if entry.is_file():
        return
    try:
        bucket.mkdir(parents=True, exist_ok=True)
        payload = json.dumps(
            {
                "rc": rc,
                "out": base64.b64encode(out).decode("ascii"),
                "err": base64.b64encode(err).decode("ascii"),
            },
            separators=(",", ":"),
        )
        tmp = bucket / f".tmp-{key}-{os.getpid()}.{threading.get_ident()}.{os.urandom(4).hex()}"
        tmp.write_text(payload, encoding="utf-8")
        os.replace(tmp, entry)
    except OSError:
        pass


# Modules handled directly by Canopy's native C runtime without pulling in large CPython Lib/*.py graphs.
_NATIVE_ONLY_MODS = frozenset({
    "sys", "builtins", "math", "cmath", "operator", "itertools", "bisect", "array",
    "struct", "binascii", "time", "gc", "atexit", "errno", "signal", "fcntl", "termios",
    "select", "posix", "_thread", "zlib", "bz2", "lzma", "sqlite3", "pyexpat",
    "_sqlite3", "_bz2", "_lzma", "_ssl", "_hashlib", "_ctypes", "_cffi_backend",
    "unicodedata", "marshal", "hashlib", "_io", "_collections", "_functools", "_abc",
    "_string", "_sre", "_opcode", "_typing", "_warnings", "_ast", "_socket", "_random",
    "_contextvars", "_codecs", "_imp", "_posixsubprocess", "_scproxy", "cffi",
    "__future__",
})
_LIB_PY_MODS_CACHE: frozenset[str] | None = None


def _stdlib_py_modules() -> frozenset[str]:
    global _LIB_PY_MODS_CACHE
    if _LIB_PY_MODS_CACHE is not None:
        return _LIB_PY_MODS_CACHE
    mods: set[str] = set()
    stdlib_path = sysconfig.get_path("stdlib")
    if stdlib_path and Path(stdlib_path).is_dir():
        for p in Path(stdlib_path).iterdir():
            if p.name.startswith("_") or p.stem in _NATIVE_ONLY_MODS or p.name in _NATIVE_ONLY_MODS:
                continue
            if p.suffix == ".py":
                mods.add(p.stem)
            elif p.is_dir() and (p / "__init__.py").is_file():
                mods.add(p.name)
    _LIB_PY_MODS_CACHE = frozenset(mods)
    return _LIB_PY_MODS_CACHE


def predict_split_candidate(path: Path, *, is_multi: bool = False) -> bool:
    """Return True when a test imports CPython Lib/ .py stdlib modules and benefits from direct split-TU build."""
    lib_mods = _stdlib_py_modules()
    if not lib_mods:
        return False
    paths = sorted(path.parent.rglob("*.py")) if is_multi else [path]
    local_names = {p.stem for p in paths} | {p.parent.name for p in paths}
    imported: set[str] = set()
    for p in paths:
        try:
            src = p.read_text(encoding="utf-8", errors="replace")
            if "import" not in src:
                continue
            with py_warnings.catch_warnings():
                py_warnings.simplefilter("ignore", SyntaxWarning)
                tree = ast.parse(src)
        except (OSError, SyntaxError):
            continue
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    imported.add(alias.name.split(".")[0])
            elif isinstance(node, ast.ImportFrom) and node.level == 0 and node.module:
                top = node.module.split(".")[0]
                # `from typing import ...` in typed tests is handled statically without Lib/typing.py.
                if top != "typing":
                    imported.add(top)
    return bool((imported - local_names) & lib_mods)
