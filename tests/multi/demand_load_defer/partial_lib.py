import base_mod

EVENTS = ["partial_lib:init"]

# Pure container globals referencing dead functions with local imports
def _dead_table_fn():
    import never_loaded_mod
    return never_loaded_mod.VALUE

DEAD_DISPATCH = {"k": _dead_table_fn}

# Pure dict-table registrar pattern (like copyreg.pickle)
DEAD_REG = {}
LIVE_REG = {}

def register_dead(k, fn):
    if not callable(fn):
        raise TypeError("fn must be callable")
    DEAD_REG[k] = fn

def register_live(k, fn):
    if not callable(fn):
        raise TypeError("fn must be callable")
    LIVE_REG[k] = fn

def _dead_registered():
    import never_loaded_mod
    return never_loaded_mod.VALUE

def _live_registered(n: int) -> int:
    import lazy_live_mod
    return lazy_live_mod.compute(n)

register_dead("unused", _dead_registered)
register_live("active", _live_registered)

# Cross-module deferrable class (unused -> dead method import never triggered)
class UnusedChild(base_mod.PureBase):
    def copy(self):
        import never_loaded_mod
        return never_loaded_mod.VALUE

# Cross-module deferrable class (used -> only live methods reachable)
class UsedChild(base_mod.PureBase):
    tag = "used_child"

    def unused_method(self):
        import never_loaded_mod
        return never_loaded_mod.VALUE

# Subclass of HookBase: __init_subclass__ side effect MUST be preserved even if class is unused!
class UnusedHookedChild(base_mod.HookBase):
    pass

def dead_top_fn():
    import never_loaded_mod
    return never_loaded_mod.VALUE

def live_top_fn(x: int) -> int:
    return LIVE_REG["active"](x)
