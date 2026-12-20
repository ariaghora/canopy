import sys

BASE = 5
setattr(sys.modules[__name__], "GENERATED", "gen")
for _i in range(3):
    globals()["G%d" % _i] = _i * _i


def plain(x):
    return x + BASE
