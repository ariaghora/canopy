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


def rpath_entries(binary: Path) -> list[str]:
    if sys.platform != "darwin" or shutil.which("otool") is None:
        return []
    lines = subprocess.run(["otool", "-l", str(binary)], capture_output=True, text=True).stdout.splitlines()
    out: list[str] = []
    for i, ln in enumerate(lines):
        if "cmd LC_RPATH" in ln and i + 2 < len(lines):
            p = lines[i + 2].strip()
            if p.startswith("path "):
                p = p[len("path "):].split(" (offset", 1)[0]
            out.append(p)
    return out


TINY_CFFI_C = r"""
#include <stdint.h>
#include <stddef.h>

typedef void PyObject;
extern PyObject *PyImport_ImportModule(const char *name);
extern PyObject *PyObject_CallMethod(PyObject *obj, const char *name, const char *format, ...);
extern PyObject *PyLong_FromLong(long v);
extern long PyLong_AsLong(PyObject *obj);
extern int PyArg_UnpackTuple(PyObject *args, const char *name, ptrdiff_t min, ptrdiff_t max, ...);

static void *cffi_exports[48];

typedef struct { const char *name; void *address; void *type_op; void *size_or_direct_fn; } cffi_global_s;
typedef struct {
    void **types;
    const cffi_global_s *globals;
    const void *fields;
    const void *struct_unions;
    const void *enums;
    const void *typenames;
    int num_globals;
    int num_struct_unions;
    int num_enums;
    int num_typenames;
    const char *const *includes;
    int num_types;
    int flags;
} cffi_type_context_s;

static PyObject *tiny_add(PyObject *self, PyObject *args) {
    (void)self;
    PyObject *a = NULL, *b = NULL;
    if (!PyArg_UnpackTuple(args, "add", 2, 2, &a, &b)) return NULL;
    return PyLong_FromLong(PyLong_AsLong(a) + PyLong_AsLong(b) + TINY_OFFSET);
}

static void *tiny_types[] = {
    (void *)((uintptr_t)(13u | (7u << 8))),
    (void *)((uintptr_t)(1u  | (7u << 8))),
    (void *)((uintptr_t)(1u  | (7u << 8))),
    (void *)((uintptr_t)(15u | (0u << 8))),
};
static const cffi_global_s tiny_globals[] = {
    { "add", (void *)tiny_add, (void *)((uintptr_t)(23u | (0u << 8))), NULL },
};
static const cffi_type_context_s tiny_ctx = {
    tiny_types, tiny_globals, NULL, NULL, NULL, NULL,
    1, 0, 0, 0, NULL, 4, 0,
};
static void *tiny_init_struct[4] = {
    (void *)"relocpkg._tiny_cffi",
    (void *)0x2601,
    (void *)cffi_exports,
    (void *)&tiny_ctx,
};

PyObject *PyInit__tiny_cffi(void) {
    PyObject *cb = PyImport_ImportModule("_cffi_backend");
    if (!cb) return NULL;
    return PyObject_CallMethod(cb, "_init_cffi_1_0_external_module", "n", (ptrdiff_t)(uintptr_t)tiny_init_struct);
}
"""


def build_tiny_cffi_so(src_c: Path, out_so: Path, offset: int) -> None:
    cmd = ["cc", "-shared", "-fPIC", f"-DTINY_OFFSET={offset}", str(src_c), "-o", str(out_so)]
    if sys.platform == "darwin":
        cmd[2:2] = ["-undefined", "dynamic_lookup"]
    subprocess.run(cmd, check=True)


def run_reloc_cffi_tests(canopy: str, tmp: Path) -> tuple[int, int]:
    ran = 0
    failures = 0
    root = tmp / "reloc_cffi"
    root.mkdir()
    c_src = root / "tiny_cffi.c"
    c_src.write_text(TINY_CFFI_C)

    build_dir = root / "build_pkg"
    pkg_dir = build_dir / "relocpkg"
    pkg_dir.mkdir(parents=True)
    (pkg_dir / "__init__.py").write_text("")
    basename = "_tiny_cffi.cpython-313-darwin.so" if sys.platform == "darwin" else "_tiny_cffi.cpython-313-linux.so"
    build_so = pkg_dir / basename
    build_tiny_cffi_so(c_src, build_so, 999)

    app_py = root / "app.py"
    app_py.write_text(
        "import sys\n"
        "import relocpkg._tiny_cffi as rc\n"
        "print('VAL=' + str(rc.lib.add(3, 4)))\n"
        "print('FILE=' + rc.__file__)\n"
        "print('SYSMOD=' + sys.modules['relocpkg._tiny_cffi'].__file__)\n"
    )
    compiled = root / "compiled_app"
    c = subprocess.run([canopy, "--path", str(build_dir), str(app_py), "-o", str(compiled)], capture_output=True, text=True)
    if c.returncode != 0:
        print("FAIL reloc_cffi_compile:\n%s" % c.stderr)
        return 0, 1
    libs = linked_libs(compiled)
    if "python" in libs.lower():
        print("FAIL reloc_cffi_no_libpython:\n%s" % libs)
        return 0, 1
    if sys.platform == "darwin":
        rps = rpath_entries(compiled)
        want_rps = ["@executable_path", "@executable_path/lib", "@executable_path/../lib", "@executable_path/../Frameworks"]
        if rps[:4] != want_rps:
            print("FAIL reloc_cffi_rpaths: got %r, expected %r" % (rps, want_rps))
            failures += 1
        else:
            print("PASS reloc_cffi_rpaths")
            ran += 1

    # Delete the build-time .so completely so build-time fallback cannot succeed.
    build_so.unlink()

    reloc_so = root / "reloc_100.so"
    override_so = root / "override_200.so"
    build_tiny_cffi_so(c_src, reloc_so, 100)
    build_tiny_cffi_so(c_src, override_so, 200)

    layouts: list[tuple[str, str, str]] = [
        ("side_by_side", "app", basename),
        ("leaf_so", "app", "_tiny_cffi.so"),
        ("pkg_rel", "app", f"relocpkg/{basename}"),
        ("exe_lib", "app", f"lib/{basename}"),
        ("parent_lib", "bin/app", f"lib/{basename}"),
        ("app_frameworks", "App.app/Contents/MacOS/app", f"App.app/Contents/Frameworks/{basename}"),
    ]
    if sys.platform == "darwin":
        layouts.insert(2, ("leaf_dylib", "app", "_tiny_cffi.dylib"))

    for name, exe_rel, lib_rel in layouts:
        cdir = root / f"case_{name}"
        ep = cdir / exe_rel
        lp = cdir / lib_rel
        ep.parent.mkdir(parents=True, exist_ok=True)
        lp.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(compiled, ep)
        shutil.copy2(reloc_so, lp)
        env = os.environ.copy()
        env.pop("CANOPY_LIB_DIR", None)
        r = subprocess.run([str(ep)], cwd=tempfile.gettempdir(), env=env, capture_output=True, text=True)
        lines = dict(ln.split("=", 1) for ln in r.stdout.strip().splitlines() if "=" in ln)
        if (r.returncode != 0 or lines.get("VAL") != "107" or
                os.path.realpath(lines.get("FILE", "")) != str(lp.resolve()) or
                lines.get("FILE") != lines.get("SYSMOD")):
            print("FAIL reloc_%s: rc=%d out=%r err=%r" % (name, r.returncode, r.stdout, r.stderr))
            failures += 1
        else:
            print("PASS reloc_%s" % name)
            ran += 1

    # CANOPY_LIB_DIR colon-separated override wins over side-by-side.
    env_d1 = root / "env_empty"
    env_d2 = root / "env_override"
    env_d1.mkdir()
    env_d2.mkdir()
    shutil.copy2(override_so, env_d2 / basename)
    cdir = root / "case_env_override"
    cdir.mkdir()
    ep = cdir / "app"
    shutil.copy2(compiled, ep)
    shutil.copy2(reloc_so, cdir / basename)
    env = os.environ.copy()
    env["CANOPY_LIB_DIR"] = f"{env_d1}:{env_d2}"
    r = subprocess.run([str(ep)], cwd=tempfile.gettempdir(), env=env, capture_output=True, text=True)
    lines = dict(ln.split("=", 1) for ln in r.stdout.strip().splitlines() if "=" in ln)
    if r.returncode != 0 or lines.get("VAL") != "207" or os.path.realpath(lines.get("FILE", "")) != str((env_d2 / basename).resolve()):
        print("FAIL reloc_canopy_lib_dir: rc=%d out=%r err=%r" % (r.returncode, r.stdout, r.stderr))
        failures += 1
    else:
        print("PASS reloc_canopy_lib_dir")
        ran += 1

    # Non-masking: corrupt existing candidate raises ImportError naming that candidate path.
    bad_dir = root / "case_corrupt"
    bad_dir.mkdir()
    bad_ep = bad_dir / "app"
    shutil.copy2(compiled, bad_ep)
    (bad_dir / basename).write_bytes(b"corrupt binary")
    env = os.environ.copy()
    env.pop("CANOPY_LIB_DIR", None)
    r = subprocess.run([str(bad_ep)], cwd=tempfile.gettempdir(), env=env, capture_output=True, text=True)
    if r.returncode == 0 or "ImportError" not in r.stderr or basename not in r.stderr or "cannot load CFFI extension" not in r.stderr:
        print("FAIL reloc_corrupt_non_masking: rc=%d err=%r" % (r.returncode, r.stderr))
        failures += 1
    else:
        print("PASS reloc_corrupt_non_masking")
        ran += 1

    # Missing everywhere: clear ImportError listing module, expected filename, and searched dirs.
    miss_dir = root / "case_missing"
    miss_dir.mkdir()
    miss_ep = miss_dir / "app"
    shutil.copy2(compiled, miss_ep)
    r = subprocess.run([str(miss_ep)], cwd=tempfile.gettempdir(), env=env, capture_output=True, text=True)
    if r.returncode == 0 or "ImportError" not in r.stderr or "relocpkg._tiny_cffi" not in r.stderr or basename not in r.stderr or "Frameworks" not in r.stderr:
        print("FAIL reloc_missing_error: rc=%d err=%r" % (r.returncode, r.stderr))
        failures += 1
    else:
        print("PASS reloc_missing_error")
        ran += 1

    return ran, failures


def run_rpath_dlopen_tests(canopy: str, py: str, tmp: Path) -> tuple[int, int]:
    ran = 0
    failures = 0
    root = tmp / "reloc_rpath"
    root.mkdir()
    lib_c = root / "rpath_test.c"
    lib_c.write_text("int canopy_rpath_answer(int x) { return x * 10 + 7; }\n")
    lib_name = "libcanopy_rpath_test.dylib" if sys.platform == "darwin" else "libcanopy_rpath_test.so"
    built_lib = root / lib_name
    subprocess.run(["cc", "-shared", "-fPIC", str(lib_c), "-o", str(built_lib)], check=True)

    targets: list[tuple[str, Path, str]] = []
    ct_py = root / "ct_test.py"
    ct_py.write_text(
        f"import ctypes\n"
        f"lib = ctypes.CDLL({lib_name!r})\n"
        f"lib.canopy_rpath_answer.argtypes = [ctypes.c_int]\n"
        f"lib.canopy_rpath_answer.restype = ctypes.c_int\n"
        f"print('CTYPES=' + str(lib.canopy_rpath_answer(4)))\n"
    )
    ct_bin = root / "ct_bin"
    c = subprocess.run([canopy, str(ct_py), "-o", str(ct_bin)], capture_output=True, text=True)
    if c.returncode != 0:
        print("FAIL rpath_ctypes_compile:\n%s" % c.stderr)
        return 0, 1
    targets.append(("ctypes", ct_bin, "CTYPES=47"))

    if has_module(py, "cffi"):
        cffi_py = root / "cffi_test.py"
        cffi_py.write_text(
            f"import cffi\n"
            f"ffi = cffi.FFI()\n"
            f"ffi.cdef('int canopy_rpath_answer(int);')\n"
            f"lib = ffi.dlopen({lib_name!r})\n"
            f"print('CFFI=' + str(lib.canopy_rpath_answer(5)))\n"
        )
        cffi_bin = root / "cffi_bin"
        c = subprocess.run([canopy, str(cffi_py), "-o", str(cffi_bin)], capture_output=True, text=True)
        if c.returncode != 0:
            print("FAIL rpath_cffi_compile:\n%s" % c.stderr)
            failures += 1
        else:
            targets.append(("cffi", cffi_bin, "CFFI=57"))

    for tag, exe_rel, lib_rel in [
        ("side_by_side", "app", lib_name),
        ("exe_lib", "app", f"lib/{lib_name}"),
        ("parent_lib", "bin/app", f"lib/{lib_name}"),
        ("frameworks", "App.app/Contents/MacOS/app", f"App.app/Contents/Frameworks/{lib_name}"),
    ]:
        for kind, src_bin, expect in targets:
            cdir = root / f"{kind}_{tag}"
            ep = cdir / exe_rel
            lp = cdir / lib_rel
            ep.parent.mkdir(parents=True, exist_ok=True)
            lp.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src_bin, ep)
            shutil.copy2(built_lib, lp)
            env = os.environ.copy()
            env.pop("CANOPY_LIB_DIR", None)
            r = subprocess.run([str(ep)], cwd=tempfile.gettempdir(), env=env, capture_output=True, text=True)
            if r.returncode != 0 or r.stdout.strip() != expect:
                print("FAIL rpath_%s_%s: rc=%d out=%r err=%r" % (kind, tag, r.returncode, r.stdout, r.stderr))
                failures += 1
            else:
                print("PASS rpath_%s_%s" % (kind, tag))
                ran += 1

    clib_dir = root / "env_lib_dir"
    clib_dir.mkdir()
    shutil.copy2(built_lib, clib_dir / lib_name)
    for kind, src_bin, expect in targets:
        cdir = root / f"{kind}_env_dir"
        cdir.mkdir()
        ep = cdir / "app"
        shutil.copy2(src_bin, ep)
        env = os.environ.copy()
        env["CANOPY_LIB_DIR"] = str(clib_dir)
        r = subprocess.run([str(ep)], cwd=tempfile.gettempdir(), env=env, capture_output=True, text=True)
        if r.returncode != 0 or r.stdout.strip() != expect:
            print("FAIL rpath_%s_canopy_lib_dir: rc=%d out=%r err=%r" % (kind, r.returncode, r.stdout, r.stderr))
            failures += 1
        else:
            print("PASS rpath_%s_canopy_lib_dir" % kind)
            ran += 1

    return ran, failures


def run_pyray_app_bundle_test(canopy: str, py: str, tmp: Path) -> tuple[int, int]:
    if not has_module(py, "pyray"):
        print("SKIP pyray_app_bundle (pyray not importable by %s)" % py)
        return 0, 0
    root = tmp / "pyray_bundle"
    root.mkdir()
    pyray_so = subprocess.run(
        [py, "-c", "import raylib._raylib_cffi as m; print(m.__file__)"],
        capture_output=True, text=True, check=True,
    ).stdout.strip()
    ref_color = subprocess.run(
        [py, "-c", "import pyray as pr; print(pr.color_to_int(pr.WHITE))"],
        capture_output=True, text=True, check=True,
    ).stdout.strip()
    src = root / "pyray_app.py"
    src.write_text(
        "import pyray as pr\n"
        "import raylib._raylib_cffi as rc\n"
        "print('COLOR=' + str(pr.color_to_int(pr.WHITE)))\n"
        "print('FILE=' + rc.__file__)\n"
    )
    compiled = root / "pyray_bin"
    c = subprocess.run([canopy, str(src), "-o", str(compiled)], capture_output=True, text=True)
    if c.returncode != 0:
        print("FAIL pyray_app_bundle: compile failed\n%s" % c.stderr)
        return 0, 1
    app_macos = root / "PyrayDemo.app" / "Contents" / "MacOS"
    app_fw = root / "PyrayDemo.app" / "Contents" / "Frameworks"
    app_macos.mkdir(parents=True)
    app_fw.mkdir(parents=True)
    shutil.copy2(compiled, app_macos / "app")
    fw_so = app_fw / os.path.basename(pyray_so)
    shutil.copy2(pyray_so, fw_so)
    env = os.environ.copy()
    env.pop("CANOPY_LIB_DIR", None)
    r = subprocess.run([str(app_macos / "app")], cwd=tempfile.gettempdir(), env=env, capture_output=True, text=True)
    lines = dict(ln.split("=", 1) for ln in r.stdout.strip().splitlines() if "=" in ln)
    if (r.returncode != 0 or lines.get("COLOR") != ref_color or
            os.path.realpath(lines.get("FILE", "")) != str(fw_so.resolve()) or
            ".venv" in lines.get("FILE", "")):
        print("FAIL pyray_app_bundle: rc=%d out=%r err=%r" % (r.returncode, r.stdout, r.stderr))
        return 0, 1
    print("PASS pyray_app_bundle")
    return 1, 0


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
        for fn in (
            lambda: run_reloc_cffi_tests(args.canopy, Path(tmp)),
            lambda: run_rpath_dlopen_tests(args.canopy, py, Path(tmp)),
            lambda: run_pyray_app_bundle_test(args.canopy, py, Path(tmp)),
        ):
            r_ok, r_fail = fn()
            ran += r_ok
            failures += r_fail
    print("%d passed, %d failed" % (ran, failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
