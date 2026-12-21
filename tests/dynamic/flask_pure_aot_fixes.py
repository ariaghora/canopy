# Regression tests for pure-AOT Flask/Werkzeug/Jinja2/Click/importlib.metadata fixes.
import ast
import builtins
import io
import sys


# 1. property() and property.__init__() keyword arguments
class Box:
    def __init__(self, v):
        self._v = v

    def _get(self):
        return self._v

    def _set(self, v):
        self._v = v

    def _del(self):
        self._v = None

    val = property(fget=_get, fset=_set, fdel=_del, doc="boxed value")


b = Box(10)
print("prop_kw:", b.val)
b.val = 25
print("prop_kw_set:", b.val)
del b.val
print("prop_kw_del:", b.val)


# 2. property subclass overriding __get__, __set__, __delete__ (cached_property pattern)
_MISSING = object()


class CachedProp(property):
    def __init__(self, fget, name=None, doc=None):
        super().__init__(fget, doc=doc)
        self.__name__ = name or fget.__name__

    def __get__(self, obj, owner=None):
        if obj is None:
            return self
        val = obj.__dict__.get(self.__name__, _MISSING)
        if val is _MISSING:
            val = self.fget(obj)
            obj.__dict__[self.__name__] = val
        return val

    def __set__(self, obj, value):
        obj.__dict__[self.__name__] = value

    def __delete__(self, obj):
        obj.__dict__.pop(self.__name__, None)


class Counter:
    def __init__(self):
        self.calls = 0

    @CachedProp
    def computed(self):
        self.calls += 1
        return self.calls * 10


c = Counter()
print("cached1:", c.computed, c.calls)
print("cached2:", c.computed, c.calls)
c.computed = 999
print("cached_set:", c.computed, c.calls)
del c.computed
print("cached_del:", c.computed, c.calls)


# 3. __debug__ constant and builtins.__debug__
print("debug:", __debug__, builtins.__debug__, type(__debug__).__name__)


# 4. ast.JoinedStr with arbitrary ast.expr items (werkzeug.routing.rules pattern)
def _fmt_seg(x):
    return f"<{x}>"


call_node = ast.Call(
    func=ast.Name(id="_fmt_seg", ctx=ast.Load()),
    args=[ast.Name(id="name", ctx=ast.Load())],
    keywords=[],
)
js = ast.JoinedStr(values=[ast.Constant("/u/"), call_node, ast.Name(id="suffix", ctx=ast.Load())])
fn_ast = ast.parse("def build(name, suffix): pass").body[0]
fn_ast.body = [ast.Return(value=js)]
mod_ast = ast.parse("")
mod_ast.body = [fn_ast]
for node in ast.walk(mod_ast):
    if hasattr(node, "lineno"):
        node.lineno = 1
        node.col_offset = 0
    if hasattr(node, "end_lineno"):
        node.end_lineno = 1
        node.end_col_offset = 0
code_obj = compile(mod_ast, "<joined_expr>", "exec")
ns = {"_fmt_seg": _fmt_seg}
exec(code_obj, ns)
print("joined_ast:", ns["build"]("alice", "/profile"))


# 5. ModuleNotFoundError subclass with read-only @property def name (PackageNotFoundError pattern)
class PkgNotFound(ModuleNotFoundError):
    def __str__(self):
        return f"missing {self.name}"

    @property
    def name(self):
        (nm,) = self.args
        return nm


try:
    raise PkgNotFound("demo-pkg")
except ModuleNotFoundError as exc:
    print("pkg_exc:", exc.name, str(exc))


# 6. sys.monitoring constants and tool lifecycle
ev = sys.monitoring.events
print("sysmon_ev:", ev.NO_EVENTS, ev.PY_START, ev.LINE, ev.RAISE, sys.monitoring.DEBUGGER_ID)
tid = sys.monitoring.COVERAGE_ID
print("sysmon_init:", sys.monitoring.get_tool(tid))
sys.monitoring.use_tool_id(tid, "demo")
sys.monitoring.set_events(tid, ev.PY_START | ev.PY_RETURN)
print("sysmon_active:", sys.monitoring.get_tool(tid), sys.monitoring.get_events(tid))
sys.monitoring.clear_tool_id(tid)
print("sysmon_cleared:", sys.monitoring.get_events(tid))
sys.monitoring.free_tool_id(tid)
print("sysmon_freed:", sys.monitoring.get_tool(tid))


# 7. builtins.input with redirected sys.stdin / sys.stdout
old_in, old_out = sys.stdin, sys.stdout
try:
    setattr(sys, "stdin", io.StringIO("first\r\nsecond\n"))
    setattr(sys, "stdout", io.StringIO())
    l1 = builtins.input("P1:")
    l2 = builtins.input()
    got_eof = False
    try:
        builtins.input("P3:")
    except EOFError:
        got_eof = True
    captured_prompt = sys.stdout.getvalue()
finally:
    setattr(sys, "stdin", old_in)
    setattr(sys, "stdout", old_out)
print("input:", l1, l2, got_eof, repr(captured_prompt))


# 8. math module via dynamic eval/getattr
print("math_dyn:", eval("getattr(__import__('math'), 'ceil')(1.2)"), eval("getattr(__import__('math'), 'floor')(1.8)"))
