def _boom() -> None:
    raise AttributeError("simulated")


try:
    _boom()
    from defs import *
except AttributeError:
    pass
