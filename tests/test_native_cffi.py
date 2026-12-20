#!/usr/bin/env python3
"""Native _cffi_backend / pyray tests (no --pybridge).

For each tests/ffi/native_*.py the program is compiled with canopy (no --pybridge) and its
stdout and exit code must equal the reference interpreter's.  The window applications
(tests/ffi/window_*.py) are only compiled, since they need a display.  Every binary must
link no libpython.  Tests whose packages (cffi, pyray) are missing in the reference
interpreter are reported as SKIPPED.

  python3 tests/test_native_cffi.py [--canopy PATH] [--python PATH]

The reference interpreter defaults to $VIRTUAL_ENV/bin/python3, else python3.
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FFI_DIR = ROOT / "tests" / "ffi"
NEEDS = {"native_cffi_backend.py": "cffi", "native_pyray_headless.py": "pyray",
         "window_app_import_as.py": "pyray", "window_app_star.py": "pyray"}


def has_module(py: str, name: str) -> bool:
    r = subprocess.run([py, "-c", "import " + name], capture_output=True)
    return r.returncode == 0


def linked_libs(binary: Path) -> str:
    tool = "otool" if sys.platform == "darwin" else "ldd"
    args = [tool, "-L", str(binary)] if tool == "otool" else [tool, str(binary)]
    if shutil.which(tool) is None:
        return ""
    return subprocess.run(args, capture_output=True, text=True).stdout


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--canopy", default=str(ROOT / "canopy"))
    ap.add_argument("--python", default="")
    args = ap.parse_args()
    venv = os.environ.get("VIRTUAL_ENV", "")
    py = args.python or (os.path.join(venv, "bin", "python3") if venv else "python3")
    failures = 0
    ran = 0
    with tempfile.TemporaryDirectory(prefix="canopy_ffi_") as tmp:
        for src in sorted(FFI_DIR.glob("*.py")):
            name = src.name
            mod = NEEDS.get(name, "")
            if mod and not has_module(py, mod):
                print("SKIP %s (%s not importable by %s)" % (name, mod, py))
                continue
            binary = Path(tmp) / src.stem
            c = subprocess.run([args.canopy, str(src), "-o", str(binary)], capture_output=True, text=True)
            if c.returncode != 0:
                print("FAIL %s: compile failed\n%s" % (name, c.stderr))
                failures += 1
                continue
            libs = linked_libs(binary)
            if "python" in libs.lower():
                print("FAIL %s: binary links libpython:\n%s" % (name, libs))
                failures += 1
                continue
            if name.startswith("window_"):
                print("PASS %s (compiled, no libpython)" % name)
                ran += 1
                continue
            ref = subprocess.run([py, str(src)], capture_output=True)
            got = subprocess.run([str(binary)], capture_output=True)
            if ref.stdout != got.stdout or ref.returncode != got.returncode:
                print("FAIL %s: output differs (python rc=%d, canopy rc=%d)" % (name, ref.returncode, got.returncode))
                print("--- python\n%s--- canopy\n%s" % (ref.stdout.decode(errors="replace"), got.stdout.decode(errors="replace")))
                failures += 1
                continue
            print("PASS %s" % name)
            ran += 1
    print("%d passed, %d failed" % (ran, failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
