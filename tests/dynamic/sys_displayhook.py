import builtins
import io
import sys

print("has:", hasattr(sys, "displayhook"), hasattr(sys, "__displayhook__"), hasattr(sys, "__excepthook__"))
print("same:", id(sys.displayhook) == id(sys.__displayhook__), id(sys.excepthook) == id(sys.__excepthook__))

# Test displayhook with redirected stdout and builtins._
buf = io.StringIO()
old_stdout = sys.stdout
sys_mod = sys
try:
    setattr(sys_mod, "stdout", buf)
    r0 = sys.displayhook(None)
    has_u0 = hasattr(builtins, "_")
    r1 = sys.displayhook(42)
    u1 = getattr(builtins, "_")
    r2 = sys.displayhook("hello")
    u2 = getattr(builtins, "_")
    r3 = sys.displayhook([1, 2])
    u3 = getattr(builtins, "_")
finally:
    setattr(sys_mod, "stdout", old_stdout)

print("none:", r0, has_u0)
print("vals:", r1, u1, r2, u2, r3, u3)
print("buf:", repr(buf.getvalue()))

# Test lost sys.stdout -> RuntimeError
old_stdout = sys.stdout
lost_err = ""
try:
    setattr(sys_mod, "stdout", None)
    try:
        sys.displayhook(1)
        lost_err = "UNEXPECTED_OK"
    except RuntimeError as e:
        lost_err = type(e).__name__ + " " + str(e)
finally:
    setattr(sys_mod, "stdout", old_stdout)
print("lost_stdout:", lost_err)

# Test wrong argument counts
for args in [(), (1, 2)]:
    try:
        sys.displayhook(*args)
    except TypeError as e:
        print("argc:", len(args), type(e).__name__, "takes exactly one argument" in str(e))

# Test swapping & restoring sys.displayhook (werkzeug.debug.console pattern)
seen = []
orig_dh = sys.displayhook

def custom_dh(obj):
    seen.append(obj)
    return orig_dh(obj)

buf2 = io.StringIO()
try:
    setattr(sys_mod, "displayhook", custom_dh)
    setattr(sys_mod, "stdout", buf2)
    sys.displayhook("wrapped")
finally:
    setattr(sys_mod, "stdout", old_stdout)
    setattr(sys_mod, "displayhook", orig_dh)

print("wrapped:", seen, repr(buf2.getvalue()), id(sys.displayhook) == id(sys.__displayhook__))
