# Differential test for sound rt_unbound_global / needs_set_flag elision
# across always-bound globals, conditional globals, del, try/except, late
# bindings, and globals() mutation.

ALWAYS_INT = 42
ALWAYS_STR = "steady"
ALWAYS_LIST = [1, 2, 3]


def read_always(n: int) -> tuple[int, str, int]:
    acc = 0
    for i in range(n):
        acc += ALWAYS_INT + ALWAYS_LIST[i % len(ALWAYS_LIST)]
    return (acc, ALWAYS_STR, ALWAYS_INT)


FLAG = False
if FLAG:
    COND_G = 10


# Reading a conditionally assigned global twice inside try/except must still
# raise NameError on the second read (no false latch on failing read).
for i in range(2):
    try:
        v = COND_G
        print("cond", i, v)
    except NameError:
        print("cond", i, "NameError")

COND_G = 123
for i in range(2):
    try:
        v = COND_G
        print("cond_after", i, v)
    except NameError:
        print("cond_after", i, "NameError")


# Module-level try where assignment is skipped on exception must remain unbound.
try:
    if True:
        raise ValueError("mod boom")
    MOD_TRY_G = 55
except ValueError:
    pass

for i in range(2):
    try:
        print("mod_try_g:", i, MOD_TRY_G)
    except NameError:
        print("mod_try_g:", i, "NameError")


def read_del() -> int:
    return DEL_G


DEL_G = 10
print("del_1:", read_del())
del DEL_G
for i in range(2):
    try:
        print("del_2:", i, DEL_G)
    except NameError:
        print("del_2:", i, "NameError")
DEL_G = 20
print("del_3:", read_del())

# Deleting a global conditionally in a loop must keep the unbound check intact
step = 0
while step < 3:
    try:
        print("del_loop:", step, DEL_G)
    except NameError:
        print("del_loop:", step, "NameError")
    step += 1
    if step == 1:
        del DEL_G
    if step == 2:
        DEL_G = 30
DEL_G = 40
print("del_4:", read_del())


# globals() dynamic assignment and reading must preserve exact binding semantics
DYN_G = 500


def read_dyn() -> int:
    return DYN_G


print("dyn_1:", read_dyn())
globals()["DYN_G"] = 999
print("dyn_2:", read_dyn())

print("always:", read_always(4))
