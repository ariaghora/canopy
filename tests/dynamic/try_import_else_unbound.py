# Guarded try/except ImportError with else: class and flag-gated reads of the failed import name (urllib3.response zstd pattern).
import sys

try:
    if sys.version_info >= (3, 14):
        from _canopy_nonexistent_pkg_a import opt_mod
    else:
        from _canopy_nonexistent_pkg_b import opt_mod
except ImportError:
    HAS_OPT = False
else:
    HAS_OPT = True

    class OptDecoder:
        def __init__(self):
            self._obj = opt_mod.Decompressor()


ERRORS: tuple = (ValueError,)
if HAS_OPT:
    ERRORS += (opt_mod.Error,)


def make_decoder(mode: str):
    if HAS_OPT and mode == "opt":
        return OptDecoder()
    return mode


print("HAS_OPT:", HAS_OPT)
print("ERRORS:", len(ERRORS))
print("make:", make_decoder("plain"))
try:
    _ = opt_mod.foo
except NameError as e:
    print("NameError:", str(e))
