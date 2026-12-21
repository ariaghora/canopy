import wrapper
import wrapper_fail

FLAG = True
if FLAG:
    LOCAL_COND = 99
if not FLAG:
    NEVER_SET = 1

COND_DEL = 10
if FLAG:
    del COND_DEL

COND_KEEP = 20
if not FLAG:
    del COND_KEEP


class Reader:
    def get_keys(self) -> tuple[int, int, float]:
        return (wrapper.KEY_LEFT, wrapper.KEY_RIGHT, wrapper.SCALE)

    def get_missing(self) -> int:
        return wrapper_fail.KEY_LEFT


def read_local_cond() -> int:
    return LOCAL_COND


def read_never_set() -> int:
    return NEVER_SET


def read_cond_del() -> int:
    return COND_DEL


def read_cond_keep() -> int:
    return COND_KEEP


def call_dyn(fn) -> object:
    return fn()


r = Reader()
print("ok_method:", r.get_keys())
print("ok_local:", read_local_cond(), call_dyn(read_local_cond))
print("ok_keep:", read_cond_keep(), call_dyn(read_cond_keep))

for label, fn in [
    ("mod_attr_direct", lambda: r.get_missing()),
    ("mod_attr_dyn", lambda: call_dyn(lambda: wrapper_fail.KEY_LEFT)),
    ("bare_never_direct", read_never_set),
    ("bare_never_dyn", lambda: call_dyn(read_never_set)),
    ("cond_del_direct", read_cond_del),
    ("cond_del_dyn", lambda: call_dyn(read_cond_del)),
]:
    try:
        fn()
    except Exception as e:
        print(label, type(e).__name__, str(e))
