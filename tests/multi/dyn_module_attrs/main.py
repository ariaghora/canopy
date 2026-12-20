# A module that mutates itself at import time (setattr on its own module object, sys.modules[__name__],
# globals(), vars()) is accessed with names the compiler cannot see: unknown attributes are looked up at
# run time, a missing one still raises AttributeError, and the statically known names still work.
import dynmod
from dynmod import fn_1, EXTRA, VIA_GLOBALS

print("attr:", dynmod.fn_3(1), dynmod.EXTRA, dynmod.STATIC_VAL, dynmod.static_fn(21))
print("globals:", dynmod.VIA_GLOBALS, dynmod.VIA_VARS)
print("from:", fn_1(5), EXTRA, VIA_GLOBALS)
try:
    print(dynmod.no_such_name)
except AttributeError as e:
    print("missing ok", type(e).__name__)
print(hasattr(dynmod, "fn_2"), hasattr(dynmod, "fn_9"), getattr(dynmod, "fn_0")(4))
