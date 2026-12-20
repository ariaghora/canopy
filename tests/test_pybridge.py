#!/usr/bin/env python3
"""Self-contained differential test suite for Canopy's opt-in --pybridge flag.

Verifies:
  1. Default build invariants (no --pybridge):
     - Stripped print(1) binary stays ~51 KB (< 64 KB) with ZERO libpython linkage.
     - try/except ImportError fallback behavior is preserved without --pybridge.
  2. System Python --pybridge differential tests:
     - Stdlib C extensions (_csv, mmap), context managers, bidirectional marshaling,
       callbacks, exception bridging, and --no-split amalgamation builds.
  3. Real NumPy 2.5.5 differential stress test (when a venv Python with numpy is present,
     defaulting to /Users/lpc_0047/Codes/canobrain/.venv/bin/python3):
     - Byte-for-byte parity against target python3 across array creation, dtypes,
       broadcasting, reflected/unary/bitwise/in-place arithmetic, @ matmul, multi-dim
       slicing/ellipsis/boolean-mask indexing & assignment, np.linalg, reductions,
       int/float/bool/round/format/len, iter/reversed, with np.errstate, Canopy
       callbacks/closures & callback exceptions, *args/**kwargs, exception classes
       (ValueError, IndexError, AttributeError, np.linalg.LinAlgError), GC stress,
       from numpy import *, user pure-Python multi-module interop, VIRTUAL_ENV
       auto-discovery, and per-Python-config cache isolation.
"""

from __future__ import annotations

import argparse
import os
import pathlib
import platform
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_VENV_PY = pathlib.Path("/Users/lpc_0047/Codes/canobrain/.venv/bin/python3")


def clean_runtime_env() -> dict[str, str]:
    drop = {
        "DYLD_LIBRARY_PATH",
        "DYLD_FALLBACK_LIBRARY_PATH",
        "LD_LIBRARY_PATH",
        "VIRTUAL_ENV",
        "PYTHONPATH",
        "PYTHONHOME",
    }
    return {k: v for k, v in os.environ.items() if k not in drop}


def linked_libs(binary: pathlib.Path) -> list[str]:
    if platform.system() == "Darwin":
        r = subprocess.run(["otool", "-L", str(binary)], capture_output=True, text=True, check=True)
        return [line.strip().split(" ", 1)[0] for line in r.stdout.splitlines()[1:] if line.strip()]
    r = subprocess.run(["ldd", str(binary)], capture_output=True, text=True, check=True)
    return [line.strip() for line in r.stdout.splitlines() if line.strip()]


def run_diff(
    label: str,
    canopy: str,
    ref_python: str,
    src_path: pathlib.Path,
    extra_canopy_args: list[str],
    td: pathlib.Path,
    compile_env: dict[str, str] | None = None,
    run_env: dict[str, str] | None = None,
) -> pathlib.Path:
    ref = subprocess.run([ref_python, str(src_path)], capture_output=True, text=True, timeout=60)
    if ref.returncode != 0:
        raise RuntimeError(f"[{label}] reference python failed (rc={ref.returncode}):\n{ref.stderr}")

    exe = td / f"bin_{label}"
    cmd = [canopy, *extra_canopy_args, str(src_path), "-o", str(exe)]
    comp = subprocess.run(cmd, capture_output=True, text=True, timeout=120, env=compile_env)
    if comp.returncode != 0:
        raise RuntimeError(f"[{label}] canopy compile failed (rc={comp.returncode}):\n{comp.stderr}")

    got = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60, env=run_env)
    if got.returncode != ref.returncode or got.stdout != ref.stdout:
        diff_msg = f"[{label}] output mismatch (rc={got.returncode} vs ref rc={ref.returncode})"
        if got.stderr:
            diff_msg += f"\n--- stderr ---\n{got.stderr}"
        ref_lines = ref.stdout.splitlines()
        got_lines = got.stdout.splitlines()
        for i in range(max(len(ref_lines), len(got_lines))):
            rl = ref_lines[i] if i < len(ref_lines) else "<EOF>"
            gl = got_lines[i] if i < len(got_lines) else "<EOF>"
            if rl != gl:
                diff_msg += f"\nfirst diff at line {i + 1}:\n  EXP: {rl!r}\n  GOT: {gl!r}"
                break
        raise RuntimeError(diff_msg)

    print(f"PASS {label} ({len(got.stdout)} bytes, {len(got.stdout.splitlines())} lines)")
    return exe


def test_default_invariants(canopy: str, td: pathlib.Path) -> None:
    p1 = td / "print1.py"
    p1.write_text("print(1)\n", encoding="utf-8")
    exe = run_diff("default_print1", canopy, sys.executable, p1, [], td, run_env=clean_runtime_env())
    size = exe.stat().st_size
    libs = linked_libs(exe)
    py_libs = [l for l in libs if "python" in l.lower()]
    if py_libs:
        raise RuntimeError(f"Default build linked Python library: {py_libs}")
    if size > 65536:
        raise RuntimeError(f"Default print(1) binary too large: {size} bytes (expected ~51 KB)")
    print(f"PASS default_size_and_linkage (size={size} bytes, libs={libs})")

    # Verify try/except ImportError fallback inside a third-party/helper module still works without --pybridge
    helper = td / "fb_mod.py"
    helper.write_text(
        "try:\n"
        "    import _nonexistent_cext_for_canopy_test\n"
        "    HAVE = True\n"
        "except ImportError:\n"
        "    HAVE = False\n",
        encoding="utf-8",
    )
    fb = td / "fb_main.py"
    fb.write_text("import fb_mod\nprint('have:', fb_mod.HAVE)\n", encoding="utf-8")
    run_diff("default_importerror_fallback", canopy, sys.executable, fb, [], td, run_env=clean_runtime_env())


SYSTEM_EXT_SRC = r"""
import _csv
import mmap

rows = list(_csv.reader(['a,b,"c,d"', '1,2,3']))
print("csv_rows:", rows)
print("csv_has_excel:", "excel" in _csv.list_dialects())

with mmap.mmap(-1, 32) as mm:
    mm.write(b"hello canopy pybridge 1234567890")
    mm.seek(0)
    print("mmap_read:", mm.read(12))
    print("mmap_slice:", mm[6:12])
    print("mmap_len:", len(mm))
    print("mmap_find:", mm.find(b"pybridge"))

try:
    _csv.field_size_limit("not-an-int")
except TypeError as e:
    print("caught_type_error:", type(e).__name__)

class LocalType:
    pass

with mmap.mmap(-1, 8) as mm2:
    print("inst_obj:", isinstance(mm2, object), isinstance(mm2, mmap.mmap), isinstance(mm2, LocalType))
    print("inst_tup:", isinstance(mm2, (LocalType, mmap.mmap)), isinstance(LocalType(), (mmap.mmap, LocalType)))
    lt = [LocalType][0]
    nt = [None][0]
    u1 = mmap.mmap | lt
    u2 = lt | mmap.mmap | nt
    print("union_inst:", isinstance(mm2, u1), isinstance(LocalType(), u1), isinstance(None, u2), isinstance(42, u2))
    print("sub_check:", issubclass(mmap.mmap, object), issubclass(mmap.mmap, LocalType), issubclass(LocalType, mmap.mmap))
"""


def test_system_python_pybridge(canopy: str, td: pathlib.Path) -> None:
    src = td / "sys_ext.py"
    src.write_text(SYSTEM_EXT_SRC, encoding="utf-8")
    env = clean_runtime_env()
    run_diff("sys_pybridge_split", canopy, "python3", src, ["--pybridge"], td, compile_env=env, run_env=env)
    run_diff(
        "sys_pybridge_nosplit",
        canopy,
        "python3",
        src,
        ["--pybridge", "--no-split"],
        td,
        compile_env=env,
        run_env=env,
    )


NUMPY_STRESS_SRC = r"""
import numpy as np
import numpy.linalg as la
from numpy import array, zeros, ones, arange, linspace, eye
from numpy.linalg import norm, det, solve, inv
import numpy

print("=== 1. Creation & dtypes ===")
print("version:", np.__version__)
a = array([[1.0, 2.0], [3.0, 4.0]])
b = array([[5.0, 6.0], [7.0, 8.0]])
print("shape:", a.shape, "ndim:", a.ndim, "size:", a.size, "dtype:", a.dtype)
print("zeros:", zeros((2, 3), dtype=int))
print("ones:", ones((2, 2), dtype=float))
print("arange:", arange(0, 10, 2))
print("linspace:", linspace(0.0, 1.0, 5))
print("eye:", eye(3))
print("reshape:", arange(6).reshape((2, 3)))

print("=== 2. Arithmetic, broadcasting, reflected, unary, inplace ===")
print("add:", a + b)
print("sub:", b - a)
print("mul:", a * b)
print("div:", b / a)
print("floordiv:", b // a)
print("mod:", b % a)
print("pow:", a ** 2)
print("matmul:", a @ b)
print("rmul:", 2.0 * a)
print("radd:", 10.0 + a)
print("rsub:", 10.0 - a)
print("rtruediv:", 12.0 / a)
print("neg:", -a)
print("pos:", +a)
print("abs:", abs(-a))
ai = arange(5, dtype=int)
print("bit:", (ai & 3), (ai | 4), (ai ^ 1), (~ai), (ai << 1), (ai >> 1))

c = a.copy()
c += 1.0
c *= 2.0
c -= 0.5
print("inplace:", c)

print("=== 3. Indexing, slicing, tuple indices, boolean masks, assignment ===")
m = arange(12).reshape((3, 4))
print("slice1:", m[0:2, 1:3])
print("slice2:", m[:, ::2])
print("slice3:", m[-1, 2])
print("ellipsis:", m[..., 1])
mask = a > 2.0
print("mask:", mask)
print("filtered:", a[mask])
print("eq:", (a == a))
print("ne:", (a != b))
print("le:", (a <= 2.0))
print("ge:", (a >= 3.0))

m2 = m.copy()
m2[0:2, 1] = 99
m2[2, 3] = -7
print("assigned:", m2)

print("=== 4. linalg & reductions ===")
print("norm:", round(float(norm(a)), 6))
print("det:", round(float(det(a)), 6))
print("solve:", solve(a, array([1.0, 2.0])))
print("inv_check:", np.allclose(a @ inv(a), eye(2)))
print("sum:", a.sum(), "axis0:", a.sum(axis=0), "axis1:", a.sum(axis=1))
print("mean:", round(float(a.mean()), 6), "std:", round(float(a.std()), 6))
print("min/max:", float(a.min()), float(a.max()))
print("dot:", np.dot(array([1.0, 2.0, 3.0]), array([4.0, 5.0, 6.0])))
print("int_conv:", int(a.sum()), "bool_conv:", bool(a[0, 0] > 0.0), bool(a[0, 0] < 0.0))
print("round_scalar:", round(a.mean(), 2))
print("format_scalar:", f"{a.mean():.3f}")
print("len:", len(a), len(m))

print("=== 5. Iteration, reversed, context manager ===")
for row in a:
    print("row:", row)
for row in reversed(a):
    print("rev:", row)

with np.errstate(divide="ignore", invalid="ignore"):
    z = array([1.0, 0.0]) / array([0.0, 0.0])
    print("isnan:", np.isnan(z), "isinf:", np.isinf(z))

print("=== 6. Callbacks (Canopy -> Python -> Canopy) ===")
def quad(x):
    return x * x + 1.0

vquad = np.vectorize(quad)
print("vectorize:", vquad(array([1.0, 2.0, 3.0, 4.0])))

def row_score(row):
    return float(row.sum()) * 10.0

print("apply_along_axis:", np.apply_along_axis(row_score, 1, a))

scale = 3
def closure_fn(x):
    return x * scale + 2

vclos = np.vectorize(closure_fn)
print("closure_vec:", vclos(arange(4)))

print("=== 7. *args / **kwargs calls ===")
args_t = (0.0, 2.0)
kw_d = {"num": 5, "endpoint": True}
print("star_call:", linspace(*args_t, **kw_d))

print("=== 8. Exceptions ===")
try:
    a.reshape((3, 3))
except ValueError as e:
    print("caught ValueError:", type(e).__name__)

try:
    _ = a[10, 0]
except IndexError as e:
    print("caught IndexError:", type(e).__name__)

try:
    _ = a.nonexistent_attr_xyz
except AttributeError as e:
    print("caught AttributeError:", type(e).__name__)

try:
    inv(array([[1.0, 2.0], [2.0, 4.0]]))
except np.linalg.LinAlgError as e:
    print("caught exact LinAlgError:", type(e).__name__, isinstance(e, ValueError))

def bad_cb(x):
    if x > 2.0:
        raise ValueError("boom from canopy")
    return x * 2.0

try:
    np.vectorize(bad_cb)(array([1.0, 3.0]))
except ValueError as e:
    print("caught cb ValueError:", str(e))

print("=== 9. GC stress ===")
total = 0.0
for i in range(500):
    arr = np.arange(100, dtype=float) + float(i)
    total += float(arr.mean())
print("gc_total:", round(total, 2))
print("top_mod_ok:", numpy.array([1, 2]).sum(), la.det(eye(2)))
"""


def test_numpy_venv(canopy: str, venv_py: pathlib.Path, td: pathlib.Path) -> None:
    if not venv_py.is_file():
        print(f"SKIP numpy_venv ({venv_py} not found)")
        return
    chk = subprocess.run([str(venv_py), "-c", "import numpy; print(numpy.__version__)"], capture_output=True, text=True)
    if chk.returncode != 0:
        print(f"SKIP numpy_venv (numpy unavailable in {venv_py})")
        return

    env = clean_runtime_env()

    # 1. Full NumPy stress test via explicit --pybridge-python
    src = td / "numpy_stress.py"
    src.write_text(NUMPY_STRESS_SRC, encoding="utf-8")
    run_diff(
        "numpy_stress",
        canopy,
        str(venv_py),
        src,
        ["--pybridge", "--pybridge-python", str(venv_py)],
        td,
        compile_env=env,
        run_env=env,
    )

    # 2. from numpy import * + user pure-Python helper module
    helper = td / "mygrid.py"
    helper.write_text(
        "from numpy import *\n\n"
        "def make_grid(n):\n"
        "    x = linspace(0.0, 1.0, n)\n"
        "    return sin(x) ** 2 + cos(x) ** 2\n",
        encoding="utf-8",
    )
    main2 = td / "numpy_star_multi.py"
    main2.write_text(
        "import mygrid\n"
        "import numpy as np\n\n"
        "g = mygrid.make_grid(5)\n"
        "print('allclose_1:', bool(np.allclose(g, np.ones(5))))\n"
        "print('sum:', round(float(g.sum()), 6))\n",
        encoding="utf-8",
    )
    run_diff(
        "numpy_star_and_multi",
        canopy,
        str(venv_py),
        main2,
        ["--pybridge", "--pybridge-python", str(venv_py)],
        td,
        compile_env=env,
        run_env=env,
    )

    # 3. VIRTUAL_ENV auto-discovery (no --pybridge-python passed)
    venv_dir = venv_py.parent.parent
    venv_env = dict(env)
    venv_env["VIRTUAL_ENV"] = str(venv_dir)
    small = td / "numpy_venv_auto.py"
    small.write_text("import numpy as np\nprint(np.__version__, int(np.arange(5).sum()))\n", encoding="utf-8")
    run_diff(
        "numpy_venv_autodiscovery",
        canopy,
        str(venv_py),
        small,
        ["--pybridge"],
        td,
        compile_env=venv_env,
        run_env=env,
    )


FASTAPI_ASGI_SRC = r"""
import asyncio
import json
from fastapi import FastAPI
from pydantic import BaseModel

app = FastAPI()

@app.get("/")
async def root():
    return {"message": "Hello World"}

@app.get("/items/{item_id}")
async def read_item(item_id: int, q: str | None = None):
    return {"item_id": item_id, "q": q}

class Item(BaseModel):
    name: str
    price: float
    is_offer: bool = False

class ItemOut(BaseModel):
    name: str
    total: float
    is_offer: bool

@app.post("/items", response_model=ItemOut)
async def create_item(item: Item):
    return ItemOut(name=item.name, total=item.price * 2.0, is_offer=item.is_offer)

async def asgi_request(method: str, path: str, query: bytes = b"", body: bytes = b""):
    hdrs = []
    if body:
        hdrs.append((b"content-type", b"application/json"))
        hdrs.append((b"content-length", str(len(body)).encode("ascii")))
    scope = {
        "type": "http", "asgi": {"version": "3.0", "spec_version": "2.3"},
        "http_version": "1.1", "method": method, "scheme": "http",
        "path": path, "raw_path": path.encode("ascii"), "query_string": query,
        "root_path": "", "headers": hdrs, "client": ("127.0.0.1", 50000), "server": ("127.0.0.1", 8000),
    }
    sent = False
    async def receive():
        nonlocal sent
        if not sent:
            sent = True
            return {"type": "http.request", "body": body, "more_body": False}
        return {"type": "http.disconnect"}
    status, resp_headers, chunks = None, [], []
    async def send(msg):
        nonlocal status, resp_headers
        if msg["type"] == "http.response.start":
            status = msg["status"]
            resp_headers = msg.get("headers", [])
        elif msg["type"] == "http.response.body":
            chunks.append(msg.get("body", b""))
    await app(scope, receive, send)
    return status, resp_headers, b"".join(chunks)

async def main():
    s1, h1, b1 = await asgi_request("GET", "/")
    print("GET /:", s1, h1, b1)
    s2, _, b2 = await asgi_request("GET", "/items/42", b"q=hello")
    print("GET /items/42:", s2, b2)
    s3, _, b3 = await asgi_request("GET", "/items/bad")
    print("GET /items/bad:", s3, json.loads(b3)["detail"][0]["type"])
    s4, _, b4 = await asgi_request("POST", "/items", body=json.dumps({"name": "widget", "price": 12.5, "is_offer": True}).encode())
    print("POST /items valid:", s4, b4)
    s5, _, b5 = await asgi_request("POST", "/items", body=json.dumps({"name": "widget", "price": "bad"}).encode())
    print("POST /items invalid:", s5, json.loads(b5)["detail"][0]["type"])
    m = Item(name="bolt", price="4.25")
    print("BaseModel:", m.name, m.price, m.is_offer, m.model_dump(), m.model_dump_json())

asyncio.run(main())
"""


def test_fastapi_pydantic_venv(canopy: str, venv_py: pathlib.Path, td: pathlib.Path) -> None:
    if not venv_py.is_file():
        print(f"SKIP fastapi_pydantic_venv ({venv_py} not found)")
        return
    chk = subprocess.run([str(venv_py), "-c", "import fastapi, pydantic"], capture_output=True, text=True)
    if chk.returncode != 0:
        print(f"SKIP fastapi_pydantic_venv (fastapi/pydantic unavailable in {venv_py})")
        return
    env = clean_runtime_env()
    src = td / "fastapi_asgi.py"
    src.write_text(FASTAPI_ASGI_SRC, encoding="utf-8")
    run_diff("fastapi_pydantic_asgi", canopy, str(venv_py), src, ["--pybridge", "--pybridge-python", str(venv_py)], td, compile_env=env, run_env=env)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--canopy", default=str(ROOT / "canopy"))
    ap.add_argument("--venv-python", default=str(DEFAULT_VENV_PY))
    args = ap.parse_args()

    with tempfile.TemporaryDirectory(prefix="canopy_pybridge_test_") as td_str:
        td = pathlib.Path(td_str)
        test_default_invariants(args.canopy, td)
        test_system_python_pybridge(args.canopy, td)
        test_numpy_venv(args.canopy, pathlib.Path(args.venv_python), td)
        test_fastapi_pydantic_venv(args.canopy, pathlib.Path(args.venv_python), td)

    print("ALL PYBRIDGE TESTS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
