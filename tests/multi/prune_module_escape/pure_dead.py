"""Non-escaping module with dead defs, closures, classes, and pure container tables."""


def _dead_helper() -> int:
    return 999


class DeadPureClass:
    X = 123

    def unused(self) -> int:
        return self.X


def _make_dead_closure():
    x = 10

    def inner() -> int:
        return x + 1

    return inner


_DEAD_CLOSURE = _make_dead_closure()


def _live_table_fn() -> str:
    return "live_table_ok"


def _dead_table_fn() -> str:
    return "dead_table_never"


_LIVE_TABLE = {"k1": _live_table_fn}
_DEAD_TABLE = {"d1": _dead_table_fn}


def live_entry(n: int) -> int:
    return n * 2 + 1


def use_live_table(k: str) -> str:
    return _LIVE_TABLE[k]()
