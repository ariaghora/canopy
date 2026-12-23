"""Differential test for demand-driven module loading, deferred pure bindings, and side-effect preservation."""

import sys
import base_mod
from partial_lib import EVENTS, UsedChild, live_top_fn

# Trigger an unrelated `.copy()` attribute ref so UnusedChild.copy would fire if UnusedChild were not deferred
d = {"a": 1}
d2 = d.copy()

child = UsedChild()
print("events:", EVENTS)
print("hooks:", base_mod.HOOK_LOG)
print("child:", child.live_base_method(), d2["a"])
print("live_top_fn:", live_top_fn(7))
print("never_loaded_in_sys:", "never_loaded_mod" in sys.modules)
print("lazy_live_in_sys:", "lazy_live_mod" in sys.modules)
print("partial_lib_in_sys:", "partial_lib" in sys.modules)
