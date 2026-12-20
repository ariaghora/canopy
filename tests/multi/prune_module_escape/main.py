"""Multi-module tree-shaking & scoped module-export pruning differential test."""

import sys

import esc_mod
import pep562_mod
import pure_dead
from star_pkg import *


# 1. Escaped module accessed via variable alias + dynamic getattr (including re-export)
def call_dyn(mod: object, name: str):
    return getattr(mod, name)()


m = esc_mod
print("esc_direct:", call_dyn(m, "esc_" + "direct"))
print("esc_reexport:", call_dyn(m, "hidden_" + "reexport"))
print("esc_sys_mods:", getattr(sys.modules["esc_mod"], "esc_" + "direct")())

# 2. from star_pkg import *
print("star_pkg:", exported_fn(), EXPORTED_VAL)

# 3. PEP 562 module __getattr__
print("pep562:", pep562_mod.dynamic_alpha, pep562_mod.dynamic_beta)

# 4. Non-escaping module with live entry, dead top-level def/closure/class, and pure table
print("pure_live:", pure_dead.live_entry(5))
print("pure_table:", pure_dead.use_live_table("k1"))
