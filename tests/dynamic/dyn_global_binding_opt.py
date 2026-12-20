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


def read_late() -> int:
    return LATE_G


try:
    print("late_before:", read_late())
except NameError:
    print("late_before: NameError")

LATE_G = 77
print("late_after:", read_late())

FLAG = False
if FLAG:
    COND_G = 10


def read_cond_twice() -> None:
    for i in range(2):
        try:
            v = COND_G
            print("cond", i, v)
        except NameError:
            print("cond", i, "NameError")


read_cond_twice()
COND_G = 123
read_cond_twice()


def read_after_try() -> None:
    try:
        if True:
            raise ValueError("boom")
        TRY_G = 99
    except ValueError:
        pass
    try:
        print("try_g:", TRY_G)
    except NameError:
        print("try_g: NameError")


# Also test module-level try where assignment is skipped on exception
try:
    if True:
        raise ValueError("mod boom")
    MOD_TRY_G = 55
except ValueError:
    pass


def read_mod_try() -> None:
    try:
        print("mod_try_g:", MOD_TRY_G)
    except NameError:
        print("mod_try_g: NameError")


read_mod_try()


def read_del() -> int:
    return DEL_G


DEL_G = 10
print("del_1:", read_del())
del DEL_G
try:
    print("del_2:", read_del())
except NameError:
    print("del_2: NameError")
DEL_G = 20
print("del_3:", read_del())


# globals() deletion must keep unbound check intact
DYN_G = 500


def read_dyn() -> int:
    return DYN_G


print("dyn_1:", read_dyn())
del globals()["DYN_G"]
try:
    print("dyn_2:", read_dyn())
except NameError:
    print("dyn_2: NameError")

print("always:", read_always(4))
