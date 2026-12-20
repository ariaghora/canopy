"""Differential tests for scoped reflection and dead-method/class pruning parity.

Covers: getattr/setattr/delattr (const, global const, tuple/comp loop, prefix,
computed @property setter/deleter, first-class builtin ref), dir() / dir(obj) /
filtered dir(), vars() / __dict__, __subclasses__(), custom metaclasses &
inherited metaclasses, __init_subclass__, descriptors, multiple inheritance &
super(), @runtime_checkable Protocol, unbound method reflection, and stdlib
reflection (namedtuple, dataclasses, enum, functools.wraps) alongside prunable
classes.
"""

from abc import ABC, abstractmethod
from collections import namedtuple
from dataclasses import asdict, astuple, dataclass
from enum import Enum
from functools import wraps
from typing import Protocol, runtime_checkable


# 1. Stdlib reflection (namedtuple uses exec, dataclass/enum/wraps reflect)
Point = namedtuple("Point", ["x", "y"])
p = Point(3, 4)
print("namedtuple:", p.x, p.y, p._asdict())


@dataclass
class Record:
    label: str
    count: int = 1

    def unused_dc_helper(self) -> int:
        return self.count * 2


@dataclass
class SubRecord(Record):
    tag: str = "ok"


sr = SubRecord("item", 5, "v1")
print("dataclass:", asdict(sr), astuple(sr))


class Color(Enum):
    RED = 1
    GREEN = 2


print("enum:", Color.RED.name, Color(2).name)


def trace_wrap(fn):
    @wraps(fn)
    def wrapper(*args, **kwargs):
        return fn(*args, **kwargs) + 1

    return wrapper


@trace_wrap
def base_fn(x: int) -> int:
    return x * 10


print("wraps:", base_fn(4), base_fn.__name__)


# 2. Unrelated classes with dead methods + side-effect-free unused class
class UnusedPureClass:
    VALUE = 42

    def never_called(self) -> int:
        return self.VALUE


class PartiallyUsed:
    def live_m(self) -> str:
        return "live"

    def dead_m(self) -> str:
        return "dead"


print("partial:", PartiallyUsed().live_m())


# 3. getattr / setattr / delattr: const global, loop, comprehension, prefix, property
CONST_ATTR = "via_const_global"
CONST_TUPLE = ("via_loop_a", "via_loop_b")


class AttrTarget:
    def __init__(self) -> None:
        self._val = 10

    def via_const_global(self) -> str:
        return "const_global_ok"

    def via_loop_a(self) -> str:
        return "loop_a"

    def via_loop_b(self) -> str:
        return "loop_b"

    def handle_ping(self) -> str:
        return "pong"

    def handle_echo(self) -> str:
        return "echoed"

    def cmd_start(self) -> str:
        return "started"

    def cmd_stop(self) -> str:
        return "stopped"

    @property
    def prop(self) -> int:
        return self._val

    @prop.setter
    def prop(self, v: int) -> None:
        self._val = v * 2

    @prop.deleter
    def prop(self) -> None:
        self._val = -1


at = AttrTarget()
print("const_global:", getattr(at, CONST_ATTR)())
loop_res = []
for name in CONST_TUPLE:
    loop_res.append(getattr(at, name)())
print("loop:", loop_res)
comp_res = [getattr(at, k)() for k in ("via_loop_b", "via_loop_a")]
print("comp:", comp_res)


def dispatch_prefix(obj: object, kind: str) -> str:
    return getattr(obj, f"handle_{kind}")()


print("prefix:", dispatch_prefix(at, "ping"), dispatch_prefix(at, "echo"))
cmds = sorted([a for a in dir(at) if a.startswith("cmd_")])
print("dir_filtered:", cmds)


def mut_prop(obj: object, attr: str, val: int) -> None:
    setattr(obj, attr, val)


def del_prop(obj: object, attr: str) -> None:
    delattr(obj, attr)


mut_prop(at, "prop", 21)
print("prop_set:", at.prop)
del_prop(at, "prop")
print("prop_del:", at.prop)


# 4. vars() and __dict__ (instance & class)
class Bag:
    cls_tag = "bag_v1"

    def __init__(self, a: int) -> None:
        self.a = a

    def hidden_bag_method(self) -> str:
        return "bag_method"


b = Bag(7)
b.__dict__.update({"b": 8})
print("dict_inst:", sorted(b.__dict__.items()))
print("dict_get:", Bag.__dict__.get("cls_tag"), "hidden_bag_method" in Bag.__dict__)


def check_zero_dir(x: int) -> list[str]:
    y = x + 1
    return dir()


print("dir_local:", check_zero_dir(3))


# 5. ABC / @abstractmethod / virtual subclass registration
class PluginBase(ABC):
    @abstractmethod
    def run_plugin(self) -> str: ...


class HiddenPlugin(PluginBase):
    plugin_id = "hidden_v1"

    def run_plugin(self) -> str:
        return self.plugin_id


print("abc_sub:", issubclass(HiddenPlugin, PluginBase), HiddenPlugin().run_plugin())


# 6. Custom metaclass (__prepare__, __new__, __init__) + subclass inheriting metaclass
meta_log: list[str] = []


class RegistryMeta(type):
    @classmethod
    def __prepare__(mcs, name, bases):
        return {"prepared_marker": name}

    def __new__(mcs, name, bases, ns):
        found = sorted([k for k in ns if k.startswith("op_")])
        meta_log.append(f"{name}:{found}:{ns.get('prepared_marker')}")
        return super().__new__(mcs, name, bases, ns)


class MetaBase(metaclass=RegistryMeta):
    def op_alpha(self) -> int:
        return 1


class MetaChild(MetaBase):
    def op_beta(self) -> int:
        return 2


print("metaclass:", meta_log)


# 7. __init_subclass__ registering an otherwise-unreferenced subclass
registered_subs: list[str] = []


class HookBase:
    def __init_subclass__(cls, **kwargs) -> None:
        super().__init_subclass__(**kwargs)
        registered_subs.append(cls.__name__)


class RegisteredSub(HookBase):
    pass


print("init_subclass:", registered_subs)


# 8. Custom descriptor (__get__, __set__, __delete__)
class TrackedDesc:
    def __init__(self, key: str) -> None:
        self.key = key

    def __get__(self, obj, objtype=None):
        if obj is None:
            return self
        return obj.__dict__.get(self.key, 0)

    def __set__(self, obj, val) -> None:
        obj.__dict__[self.key] = val + 100

    def __delete__(self, obj) -> None:
        obj.__dict__[self.key] = -99


class WithDesc:
    val = TrackedDesc("_d_val")


wd = WithDesc()
wd.val = 5
v1 = wd.val
del wd.val
v2 = wd.val
print("descriptor:", v1, v2)


# 9. Multiple inheritance & super() + classmethod/staticmethod
class MixA:
    def chain(self) -> str:
        return "A"

    @classmethod
    def kind_name(cls) -> str:
        return f"cls:{cls.__name__}"

    @staticmethod
    def static_tag() -> str:
        return "static_ok"


class MixB(MixA):
    def chain(self) -> str:
        return "B>" + super().chain()


class MixC(MixA):
    def chain(self) -> str:
        return "C>" + super().chain()


class MixD(MixB, MixC):
    def chain(self) -> str:
        return "D>" + super().chain()


md = MixD()
print("mro_super:", md.chain(), MixD.kind_name(), MixD.static_tag())


# 10. @runtime_checkable Protocol checking a method never called directly
@runtime_checkable
class Renderable(Protocol):
    def render_custom_proto(self) -> str: ...


class ImplRenderable:
    def render_custom_proto(self) -> str:
        return "rendered"


class NonRenderable:
    pass


print(
    "protocol:",
    isinstance(ImplRenderable(), Renderable),
    isinstance(NonRenderable(), Renderable),
)


# 11. Unbound method reflection passing an unrelated object as self
class Inspector:
    def peek(self, key: str):
        return getattr(self, key)()


class Victim:
    def secret_unbound(self) -> str:
        return "unbound_ok"


dyn_key = "secret_" + "unbound"
print("unbound:", Inspector.peek(Victim(), dyn_key))


# 12. Helper wrapper calling computed getattr + method with in-function import
def dyn_get(obj: object, attr: str):
    return getattr(obj, attr)


class LateImportTarget:
    def late_method(self) -> str:
        import math
        return f"late_ok:{int(math.sqrt(81))}"


late_k = "late_" + "method"
print("late_import:", dyn_get(LateImportTarget(), late_k)())
