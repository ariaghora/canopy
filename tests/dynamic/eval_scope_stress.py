# Stress test for eval/exec/compile scope resolution, pre-interned names,
# large local/free/global scopes, fast tuple unpacking, and nested scopes.

import ast

# 1. SymPy-style generated functions with large tuple unpack & return
def make_monomial_mul(n):
    a_vars = ", ".join(f"a{i}" for i in range(n))
    b_vars = ", ".join(f"b{i}" for i in range(n))
    sums = ", ".join(f"a{i} + b{i}" for i in range(n))
    src = (
        f"def monomial_mul(A, B):\n"
        f"    ({a_vars}) = A\n"
        f"    ({b_vars}) = B\n"
        f"    return ({sums})\n"
    )
    ns = {}
    exec(src, ns)
    return ns["monomial_mul"]

for sz in (4, 16, 80, 300, 1200):
    fn = make_monomial_mul(sz)
    A = tuple(range(sz))
    B = tuple(range(10, 10 + sz))
    out = fn(A, B)
    assert len(out) == sz
    assert out[0] == 10 and out[-1] == 2 * sz + 8
    # Repeated calls verify frame slot reuse and fast paths
    for k in range(3):
        out = fn(out, B)
    print(f"monomial_mul_{sz}:", out[0], out[sz // 2], out[-1])

# 2. > 4096 locals (tests heap fallback beyond stack-slot budget)
def test_huge_locals(n):
    lines = ["def huge(x):"]
    for i in range(n):
        lines.append(f"    v{i} = x + {i}")
    lines.append(f"    return v0 + v{n // 2} + v{n - 1}")
    ns = {}
    exec("\n".join(lines), ns)
    return ns["huge"](5)

print("huge_locals:", test_huge_locals(4200))

# 3. Recursive exec-defined function with > 128 locals + exception unwind
def test_recursive_budget():
    lines = ["def rec(d, fail_at):"]
    for i in range(150):
        lines.append(f"    x{i} = d + {i}")
    lines.append("    if d == fail_at:")
    lines.append("        raise ValueError(f'boom:{x0}:{x149}')")
    lines.append("    if d <= 0:")
    lines.append("        return x0 + x75 + x149")
    lines.append("    return rec(d - 1, fail_at) + x1")
    ns = {}
    exec("\n".join(lines), ns)
    rec = ns["rec"]
    print("rec_ok:", rec(40, -1))
    try:
        rec(40, 5)
    except ValueError as e:
        print("rec_exc:", str(e))
    # Budget must have been restored cleanly after exception unwind
    print("rec_after_exc:", rec(40, -1))

test_recursive_budget()

# 4. Tuple unpack where some targets are upgraded to closure cells
def test_cell_unpack():
    src = """
def outer(tup):
    (a, b, c, d, e, f) = tup
    def read_cells():
        return (b, e)
    def mutate_cells(nb, ne):
        nonlocal b, e
        b = nb
        e = ne
    return a, c, d, f, read_cells, mutate_cells
"""
    ns = {}
    exec(src, ns)
    a, c, d, f, rd, mut = ns["outer"]((10, 20, 30, 40, 50, 60))
    print("cell_unpack_init:", a, c, d, f, rd())
    mut(200, 500)
    print("cell_unpack_mut:", rd())

test_cell_unpack()

# 5. Many globals, nonlocals, and free variables (> 16 each to exercise hash maps)
def test_many_globals_nonlocals():
    gnames = [f"g{i}" for i in range(24)]
    nnames = [f"n{i}" for i in range(24)]
    lines = [
        "def outer():",
        *(f"    {nm} = {i * 3}" for i, nm in enumerate(nnames)),
        "    def middle():",
        "        global " + ", ".join(gnames),
        "        nonlocal " + ", ".join(nnames),
        "        def inner():",
        "            nonlocal " + ", ".join(nnames[:12]),
        "            n0 += 1",
        "            n11 += 2",
        "            return " + " + ".join(nnames) + " + " + " + ".join(gnames[:6]),
        "        g0 = 100",
        "        g23 = 230",
        "        n23 += 5",
        "        return inner(), g0 + g23",
        "    return middle()",
    ]
    gns = {nm: i for i, nm in enumerate(gnames)}
    exec("\n".join(lines), gns)
    res, gsum = gns["outer"]()
    print("many_gn:", res, gsum, gns["g0"], gns["g23"])

test_many_globals_nonlocals()

# 6. Shadowed globals/builtins, dynamic mutations, and del
def test_shadowed_globals_builtins():
    ns = {"x": 10, "len": lambda s: 999}
    exec(
        """
def f(s):
    return x + len(s) + abs(-3)
def del_x():
    global x
    del x
""",
        ns,
    )
    print("shadow1:", ns["f"]("abcd"))
    ns["x"] = 20
    del ns["len"]
    print("shadow2:", ns["f"]("abcd"))
    ns["del_x"]()
    try:
        ns["f"]("abcd")
    except NameError:
        print("shadow_del: NameError")
    # Custom __builtins__ dict
    custom_ns = {"__builtins__": {"abs": lambda v: v * 100}}
    print("custom_bi:", eval("abs(7)", custom_ns))

test_shadowed_globals_builtins()

# 7. Attribute access in regular exec functions and exec generators
def test_attrs_and_gen():
    src = """
class Box:
    def __init__(self, v):
        self.v = v
    def bump(self, d):
        self.v += d
        return self.v

def gen_boxes(n):
    b = Box(1)
    for i in range(n):
        b.v = b.v + i
        yield b.bump(2)
    del b.v
    yield hasattr(b, 'v')
"""
    ns = {}
    exec(src, ns)
    print("gen_boxes:", list(ns["gen_boxes"](5)))

test_attrs_and_gen()

# 8. Nested comprehensions, walrus, classes with super() and annotations
def test_comp_class_super():
    src = """
def run_all(scale):
    factor = scale
    mat = [[(last := i * factor + j) for j in range(3)] for i in range(4)]
    class Base:
        tag: str = "base"
        def calc(self, x):
            return x + factor
    class Sub(Base):
        extra: int = 7
        def calc(self, x):
            return super().calc(x) * 2 + self.extra
    return mat, last, Sub().calc(5), Base.__annotations__["tag"] is str, Sub.__annotations__["extra"] is int
"""
    ns = {}
    exec(src, ns)
    print("comp_class_super:", ns["run_all"](10))

test_comp_class_super()

# 9. Int comparisons and binops parity in eval/exec
def test_ops_and_cmps():
    ns = {}
    exec(
        """
def cmp_all(a, b):
    return (a == b, a != b, a < b, a <= b, a > b, a >= b, a + b, a - b, a * b)
""",
        ns,
    )
    print("cmp_int:", ns["cmp_all"](3, 5), ns["cmp_all"](5, 5), ns["cmp_all"](7, 5))
    # Custom richcmp returning non-bool must still work!
    class Weird:
        def __lt__(self, other):
            return "weird_lt"
        def __eq__(self, other):
            return "weird_eq"
    print("cmp_weird:", eval("w < 1", {"w": Weird()}), eval("w == 1", {"w": Weird()}))

test_ops_and_cmps()

# 10. PyCF_ONLY_AST and SyntaxError parity
tree = compile("a + b * c", "<ast_test>", "eval", ast.PyCF_ONLY_AST)
print("ast_node:", type(tree).__name__, type(tree.body).__name__)

for bad in (
    "def f(a):\n    nonlocal a\n",
    "def f(a):\n    global a\n",
    "def f():\n    global x\n    nonlocal x\n",
    "def f():\n    return [(x := i) for x in range(3)]\n",
):
    try:
        compile(bad, "<bad>", "exec")
        print("UNEXPECTED_OK")
    except SyntaxError:
        print("syntax_err_ok")
