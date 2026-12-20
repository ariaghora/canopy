import operator


class LazyMsg:
    def __init__(self, fn):
        self.fn = fn

    def __str__(self):
        return self.fn()


class Rel:
    def __init__(self, op, lhs, rhs):
        self.op = op
        self.lhs = lhs
        self.rhs = rhs

    def __bool__(self):
        raise TypeError(LazyMsg(lambda: f"cannot determine truth value: {self.lhs} {self.op} {self.rhs}"))

    def __repr__(self):
        return f"Rel({self.op!r}, {self.lhs!r}, {self.rhs!r})"


class Sym:
    def __init__(self, name):
        self.name = name

    def __repr__(self):
        return self.name

    def __lt__(self, other):
        return Rel("<", self, other)

    def __le__(self, other):
        return Rel("<=", self, other)

    def __gt__(self, other):
        return Rel(">", self, other)

    def __ge__(self, other):
        return Rel(">=", self, other)

    def __eq__(self, other):
        if isinstance(other, Sym):
            return self.name == other.name
        return Rel("==", self, other)

    def __ne__(self, other):
        if isinstance(other, Sym):
            return self.name != other.name
        return Rel("!=", self, other)


class OnlyEqRel:
    def __eq__(self, other):
        return Rel("==", "only", other)


class FalsyObj:
    def __bool__(self):
        return False

    def __repr__(self):
        return "FalsyObj()"


class TruthyObj:
    def __bool__(self):
        return True

    def __repr__(self):
        return "TruthyObj()"


class Custom:
    def __init__(self, res):
        self.res = res

    def __lt__(self, other):
        return self.res

    def __gt__(self, other):
        return self.res

    def __eq__(self, other):
        return False


class MetaCmp(type):
    def __lt__(cls, other):
        return ("meta_lt", cls.__name__, other)

    def __gt__(cls, other):
        return ("meta_gt", cls.__name__, other)

    def __eq__(cls, other):
        if isinstance(other, int):
            return ("meta_eq", cls.__name__, other)
        return NotImplemented


class MetaCls(metaclass=MetaCmp):
    pass


def wrap_rel(r):
    return ("wrapped", repr(r))


b = Sym("b_")
print("direct:", b > 0, b < 1, b >= 2, b <= 3, b == 4, b != 5)
print("reflected:", 0 < b, 1 > b, 2 <= b, 3 >= b, 4 == b, 5 != b)
print("passed:", wrap_rel(b > 0))
print("operator:", operator.gt(b, 0), operator.lt(b, 1), operator.eq(b, 2), operator.ne(b, 3))
print("eval:", eval("b > 0"), eval("0 < b"), eval("b == 9"), eval("b != 9"))

# List / tuple ordering returns rich comparison result of first differing element
print("list_lt:", [b] < [0])
print("tuple_gt:", (b,) > (0,))
print("list_eq_prefix:", [b, b] < [b, 0])

# Chained comparisons preserve non-bool falsy first link and non-bool final link
print("chain_falsy:", repr(Custom(FalsyObj()) < 1 < 2))
print("chain_truthy_final:", repr(Custom(TruthyObj()) < Custom("final") < 3))
print("chain_truthy_rel:", repr(Custom(TruthyObj()) < b < 0))
print("eval_chain_falsy:", repr(eval("Custom(FalsyObj()) < 1 < 2")))
print("eval_chain_rel:", repr(eval("Custom(TruthyObj()) < b < 0")))

# Metaclass rich comparisons
print("meta_lt:", MetaCls < 10)
print("meta_gt:", MetaCls > 20)
print("meta_eq:", MetaCls == 30)
print("meta_self:", MetaCls == MetaCls)

# Condition contexts still invoke __bool__
for label, fn in [
    ("if", lambda: 1 if (b > 0) else 0),
    ("not", lambda: not (b > 0)),
    ("bool", lambda: bool(b > 0)),
    ("only_eq_ne", lambda: OnlyEqRel() != 1),
]:
    try:
        fn()
        print(label, "no error")
    except TypeError as e:
        print(label, type(e).__name__, str(e))
