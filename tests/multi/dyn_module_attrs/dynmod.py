import sys

STATIC_VAL = 100
cur = __import__(__name__)
for i in range(4):
    setattr(cur, "fn_%d" % i, lambda x, k=i: x + k * 10)
setattr(sys.modules[__name__], "EXTRA", "hello")
globals()["VIA_GLOBALS"] = 7
vars()["VIA_VARS"] = 8


def static_fn(v):
    return v * 2
