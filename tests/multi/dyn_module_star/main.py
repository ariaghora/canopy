# `from <dynamic module> import *` copies the names the module defines at run time too.
from dynmod import *

print("star:", BASE, GENERATED, G0, G1, G2, plain(1))
try:
    print(MISSING)
except NameError as e:
    print("NameError ok")
