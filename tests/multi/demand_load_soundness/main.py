"""Differential test for demand-driven loader soundness: sys.modules, computed getattr, __dict__, PEP 562, import *, circular imports, fallbacks."""

import sys
import esc_mod
import pep562_lazy
from star_src import *
import circ_a
import circ_b

# 1. Computed getattr on module (mirrors codeop -> __future__ dynamic feature lookup)
got = [getattr(esc_mod, nm)() for nm in esc_mod.EXPORTED_NAMES]
print("getattr_mod:", got)

# 2. sys.modules lookup & vars() / __dict__ access
m = sys.modules["esc_mod"]
print("sys_mod_dict:", m.__dict__["hidden_a"](), vars(m)["hidden_b"]())

# 3. dir(mod) must work without error
print("dir_has_hidden:", "hidden_a" in dir(esc_mod))

# 4. PEP 562 module __getattr__ triggering lazy import on demand
print("pep562:", pep562_lazy.dynamic_val)

# 5. import *
print("star:", STAR_X, star_fn(5))

# 6. Circular imports
print("circ:", circ_a.from_a(3), circ_b.from_b())

# 7. try/except ImportError fallback + constant guard branch pruning
try:
    import nonexistent_demand_fallback_xyz_999
    fb = "loaded"
except ImportError:
    fb = "fallback_ok"

ALWAYS_FALSE = sys.platform == "nonexistent_os_xyz"
if ALWAYS_FALSE:
    import nonexistent_never_prefetched_xyz_999
print("fallback:", fb)
