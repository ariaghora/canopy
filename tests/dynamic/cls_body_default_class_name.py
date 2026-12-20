# Class-body method and lambda default expressions evaluate in the class namespace in source order (CPython parity).

LIMIT = 100
OUTER = "outer"
log: list[str] = []


# 1. Simple static class: shadowing module name, reassignment between defs, later binding does not affect earlier def,
# annotated defaults, keyword-only defaults, earlier method reference, @classmethod, @staticmethod, @property, lambda, genexp.
class StaticDemo:
    def before_shadow(self, x=LIMIT + 1, *, k=OUTER):
        return (x, k)

    LIMIT = 10
    OUTER = "class_outer"
    ITEMS = frozenset(["GET", "POST"])

    def after_shadow(
        self,
        x: int = LIMIT + 1,
        methods=ITEMS,
        *,
        k: str = OUTER + "!",
    ):
        return (x, sorted(methods), k)

    LIMIT = 20

    def after_reassign(self, x=LIMIT + 1):
        return x

    def helper(self):
        return 42

    def with_method_default(self, fn=helper):
        return fn(self)

    @classmethod
    def cm(cls, x=LIMIT + 2, *, tag=OUTER):
        return (cls.__name__, x, tag)

    @staticmethod
    def sm(x=LIMIT + 3, *, tag=OUTER):
        return (x, tag)

    @property
    def prop(self, extra=LIMIT + 4):
        return extra

    lam = lambda a=LIMIT + 5: a

    SEQ = [1, 2, 3]

    def with_genexp(self, vals=tuple(v * 10 for v in SEQ)):
        return vals

    # Nested def inside a method does NOT see the class namespace.
    def nested_in_method(self):
        def inner(x=LIMIT):
            return x

        return inner()


sd = StaticDemo()
print("static before_shadow:", sd.before_shadow())
print("static after_shadow:", sd.after_shadow())
print("static after_reassign:", sd.after_reassign())
print("static with_method_default:", sd.with_method_default())
print("static cm:", StaticDemo.cm(), sd.cm())
print("static sm:", StaticDemo.sm(), sd.sm())
print("static prop:", sd.prop)
print("static lam:", StaticDemo.lam())
print("static with_genexp:", sd.with_genexp())
print("static nested_in_method:", sd.nested_in_method())
print("static attrs:", StaticDemo.LIMIT, LIMIT)


# 2. Side-effect evaluation order interleaved with class attribute assignments.
def rec(tag, val):
    log.append(tag)
    return val


class OrderCheck:
    A = rec("A", 1)

    def f(self, x=rec("f", A + 10)):
        return x

    B = rec("B", 2)

    @classmethod
    def g(cls, y=rec("g", B + 20)):
        return y

    C = rec("C", 3)


print("order:", log, OrderCheck().f(), OrderCheck.g())


# 3. Dynamic / metaclass class body: reassignment, del NAME before def, shadowing, kwonly, decorators.
class Meta(type):
    pass


def deco(fn):
    def wrap(self, *args, **kwargs):
        return ("wrapped", fn(self, *args, **kwargs))

    return wrap


class DynDemo(metaclass=Meta):
    def before(self, x=LIMIT + 1):
        return x

    LIMIT = 50

    def mid(self, x=LIMIT + 1, *, k=LIMIT + 2):
        return (x, k)

    @deco
    def dec_m(self, x=LIMIT + 3):
        return x

    LIMIT = 60

    def after_re(self, x=LIMIT + 1):
        return x

    del LIMIT

    def after_del(self, x=LIMIT + 1):
        return x


dd = DynDemo()
print("dyn before:", dd.before())
print("dyn mid:", dd.mid())
print("dyn dec_m:", dd.dec_m())
print("dyn after_re:", dd.after_re())
print("dyn after_del:", dd.after_del())
print("dyn has LIMIT:", hasattr(DynDemo, "LIMIT"))


# 4. Function-local class body and nested class body.
def make_local(enclosing_val):
    Y = enclosing_val

    class Local:
        def f0(self, a=Y, b=LIMIT):
            return (a, b)

        LIMIT = enclosing_val + 10

        def f1(self, a=LIMIT, *, b=LIMIT + 1):
            return (a, b)

        del LIMIT

        def f2(self, a=LIMIT):
            return a

        class Inner:
            X = 777

            def g(self, a=X):
                return a

    return Local


Loc = make_local(300)
loc = Loc()
print("local:", loc.f0(), loc.f1(), loc.f2(), Loc.Inner().g())
