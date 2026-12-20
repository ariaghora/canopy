import collections.abc
import inspect
import sys
from typing import TypeVar


# 1. GenericAlias.__getitem__ returns types.GenericAlias, fixing collections.abc.Callable substitution
T = TypeVar("T")
U = TypeVar("U")
c1 = collections.abc.Callable[[T, int], U]
c2 = c1[float, str]
print("callable_subst:", type(c2).__name__, c2, c2.__args__)


# 2. type.__instancecheck__ and type.__subclasscheck__ (direct + super() in metaclass)
class MyMeta(type):
    def __instancecheck__(cls, inst):
        return super().__instancecheck__(inst)

    def __subclasscheck__(cls, sub):
        return super().__subclasscheck__(sub)

    def __getattr__(cls, name):
        raise AttributeError(f"no meta attr {name}")


class Base(metaclass=MyMeta):
    pass


class Sub(Base):
    pass


k_ic = "__instance" + "check__"
k_sc = "__subclass" + "check__"
tic = getattr(type, k_ic)
tsc = getattr(type, k_sc)
print("type_ic:", tic(int, 42), tic(int, "no"))
print("type_sc:", tsc(bool, int), tsc(str, int))
print("meta_ic:", isinstance(Sub(), Base), isinstance(42, Base))
print("meta_sc:", issubclass(Sub, Base), issubclass(int, Base))


# 3. getattr(obj, name, default) and hasattr(obj, name) catch AttributeError from __getattr__ / metaclass __getattr__
def make_dyn():
    class DynObj:
        def __getattr__(self, name):
            if name == "ok":
                return 99
            raise AttributeError(f"missing {name}")
    return DynObj()


d = make_dyn()
print("getattr_dyn:", getattr(d, "ok", -1), getattr(d, "nope", -1), hasattr(d, "ok"), hasattr(d, "nope"))
print("getattr_meta:", getattr(Base, "missing_meta_attr", "fallback"), hasattr(Base, "missing_meta_attr"))


# 4. inspect.signature preserves custom *varargs and **varkw names in __code__.co_varnames
def custom_sig(a, /, b=1, *items, c=2, **extra):
    return (a, b, items, c, extra)


sig = inspect.signature(custom_sig)
print("sig_params:", list(sig.parameters.keys()))
fn_val = custom_sig
print("co_varnames:", getattr(fn_val, "__" + "code__").co_varnames[:5])


# 5. NameError.name / UnboundLocalError.name / AttributeError.name + .obj
try:
    eval("no_such_ident_xyz")
except NameError as e:
    print("name_err:", e.name)

def trigger_unbound():
    if False:
        local_var_xyz = 1
    return local_var_xyz

try:
    trigger_unbound()
except UnboundLocalError as e:
    print("unbound_err:", e.name)

try:
    getattr(123, "missing_attr_xyz")
except AttributeError as e:
    print("attr_err:", e.name, e.obj is None)


# 6. types.GenericAlias.__unpacked__ and __typing_unpacked_tuple_args__
ga = list[int]
print("ga_unpacked:", getattr(ga, "__" + "unpacked__"), getattr(ga, "__typing_" + "unpacked_tuple_args__"))


# 7. Conditional function-level `from ... import` binding a closure cell
def make_imported_getter(flag):
    if flag:
        from inspect import isfunction as fn
    else:
        from inspect import isclass as fn

    def apply(x):
        return fn(x)

    return apply


print("cell_import:", make_imported_getter(True)(make_imported_getter), make_imported_getter(False)(MyMeta))


# 8. sys._framework, sys._home, sys.platlibdir, sys.implementation.version, sys._getframe(1).f_globals
print("sys_attrs:", isinstance(sys._framework, str), sys._home is None, sys.platlibdir == "lib", len(sys.implementation.version) == 5)
print("getframemodulename:", sys._getframemodulename(0))


def mutate_caller_globals():
    f = sys._getframe(1)
    f.f_globals["INJECTED_BY_FRAME"] = 777


mutate_caller_globals()
print("frame_globals:", globals()["INJECTED_BY_FRAME"])
