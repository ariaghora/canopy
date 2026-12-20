"""Package testing `from star_pkg import *` with __all__."""

from star_pkg.helper import exported_fn, unexported_fn

EXPORTED_VAL = 99
__all__ = ["exported_fn", "EXPORTED_VAL"]
