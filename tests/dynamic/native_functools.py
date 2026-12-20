import copy
import functools
import threading
import _functools


def expect_exc(fn):
    try:
        fn()
    except Exception as e:
        return (type(e).__name__, str(e))
    return None


def getd(obj, name):
    return getattr(obj, name)


def setd(obj, name, val):
    setattr(obj, name, val)


def deld(obj, name):
    delattr(obj, name)


def same(a, b):
    return id(a) == id(b)


print("=== 1. module exports & identity ===")
for name in ("Placeholder", "_PlaceholderType", "partial", "reduce", "cmp_to_key", "_lru_cache_wrapper"):
    print(name, hasattr(_functools, name), same(getattr(functools, name), getattr(_functools, name)))
print("doc:", _functools.__doc__)


print("=== 2. Placeholder & _PlaceholderType ===")
P = _functools.Placeholder
PT = _functools._PlaceholderType
print("singleton:", same(PT(), P), same(type(P), PT), PT.__module__, PT.__name__)
print("repr/reduce:", repr(P), getd(P, "__reduce__")())
print("PT(1):", expect_exc(lambda: PT(1)))
print("PT(a=1):", expect_exc(lambda: PT(a=1)))
print("set attr:", expect_exc(lambda: setattr(P, "x", 1)))
print("del attr:", expect_exc(lambda: delattr(P, "x")))


print("=== 3. subclassability ===")
class SubPartial(_functools.partial):
    pass


def add3(a, b, c=0):
    return a + b + c


sp = SubPartial(add3, 10)
print("SubPartial:", isinstance(sp, _functools.partial), sp(20, c=5))
for label, cls in (
    ("_lru_cache_wrapper", _functools._lru_cache_wrapper),
    ("_PlaceholderType", _functools._PlaceholderType),
    ("KeyWrapper", type(_functools.cmp_to_key(lambda a, b: a - b))),
):
    print("sub", label, expect_exc(lambda c=cls: type("Sub", (c,), {})))


print("=== 4. reduce ===")
print("sum:", _functools.reduce(lambda a, b: a + b, [1, 2, 3, 4]))
print("sum init pos:", _functools.reduce(lambda a, b: a + b, [1, 2, 3], 10))
print("sum init kw:", _functools.reduce(lambda a, b: a + b, [1, 2, 3], initial=100))
print("empty init:", _functools.reduce(lambda a, b: a + b, [], 99))
called = [0]


def track_add(a, b):
    called[0] += 1
    return a + b


print("single:", _functools.reduce(track_add, [42]), "calls:", called[0])
print("gen:", _functools.reduce(lambda a, b: a * 10 + b, (i for i in range(1, 5))))
print("err 0:", expect_exc(lambda: _functools.reduce()))
print("err 1:", expect_exc(lambda: _functools.reduce(track_add)))
print("err 4:", expect_exc(lambda: _functools.reduce(track_add, [1], 0, 1)))
print("err empty:", expect_exc(lambda: _functools.reduce(track_add, [])))
print("err kw:", expect_exc(lambda: _functools.reduce(track_add, [1], foo=1)))
print("err dup init:", expect_exc(lambda: _functools.reduce(track_add, [1], 0, initial=1)))


print("=== 5. cmp_to_key ===")
def rev_cmp(a, b):
    return b - a


print("sorted:", sorted([3, 1, 4, 1, 5, 9, 2], key=_functools.cmp_to_key(rev_cmp)))
K = _functools.cmp_to_key(mycmp=lambda a, b: (a % 3) - (b % 3))
print("sorted mod3:", sorted([5, 3, 4, 0, 1, 2], key=K))
k1 = K(obj=1)
k2 = K(2)
k4 = K(4)
print("ops:", k1 < k2, k1 <= k4, k1 == k4, k1 != k2, k2 > k1, k4 >= k1)
kw_hash_err = expect_exc(lambda: hash(k1))
print("hash None:", getd(type(k1), "__hash__") is None, kw_hash_err[0], kw_hash_err[1].startswith("unhashable type:"), "KeyWrapper" in kw_hash_err[1], type(k1).__name__, type(k1).__module__)
print("obj get/set/del:", k1.obj)
k1.obj = 7
print("after set:", k1.obj)
del k1.obj
print("after del:", k1.obj)
print("cmp wrong type eq:", expect_exc(lambda: k2 == 2))
print("cmp wrong type lt:", expect_exc(lambda: k2 < 2))
print("c2k no args:", expect_exc(lambda: _functools.cmp_to_key()))
print("c2k 2 args:", expect_exc(lambda: _functools.cmp_to_key(rev_cmp, 1)))
print("K no args:", expect_exc(lambda: K()))
print("K 2 args:", expect_exc(lambda: K(1, 2)))


print("=== 6. partial ===")
def collect(*a, **kw):
    return (a, tuple(sorted(kw.items())))


p = _functools.partial(collect, 1, P, 3, x=10)
print("p args/kw:", p.args, p.keywords)
print("p call:", p(2, 4, y=20, x=11))
p2 = _functools.partial(p, 20, P, 40, x=99, z=30)
print("p2 args/kw:", p2.args, p2.keywords)
print("p2 call:", p2(30))
print("p2 func is collect:", same(p2.func, collect))

# Many args (>16 pos and >16 kw)
many_kw = {f"k{i}": i for i in range(20)}
pm = _functools.partial(collect, *range(10), **many_kw)
res_m = pm(*range(10, 22), k0=999, extra=777)
print("many pos len:", len(res_m[0]), res_m[0][0], res_m[0][-1], "kw len:", len(res_m[1]), dict(res_m[1])["k0"], dict(res_m[1])["extra"])

# Partial errors
print("missing ph:", expect_exc(lambda: p()))
print("trailing ph:", expect_exc(lambda: _functools.partial(collect, P)))
print("kw ph:", expect_exc(lambda: _functools.partial(collect, a=P)))
print("non-callable:", expect_exc(lambda: _functools.partial(123)))
print("no args:", expect_exc(lambda: _functools.partial()))
print("ro func:", expect_exc(lambda: setattr(p, "func", collect)))
print("ro args:", expect_exc(lambda: setattr(p, "args", ())))
print("ro kw:", expect_exc(lambda: setattr(p, "keywords", {})))

# __dict__, __reduce__, __setstate__, __class_getitem__, __get__
p3 = _functools.partial(collect, 1)
print("p3 dict empty:", p3.__dict__)
p3.tag = "ok"
print("p3 dict:", p3.__dict__, p3.tag)
print("del dict:", expect_exc(lambda: deld(p3, "__dict__")))
print("bad dict:", expect_exc(lambda: setd(p3, "__dict__", 123)))
red_cls, red_args, red_state = getd(p3, "__reduce__")()
print("reduce:", same(red_cls, _functools.partial), red_args == (collect,), red_state[1], red_state[2], red_state[3])
p4 = _functools.partial(collect)
getd(p4, "__setstate__")((collect, (10, P, 30), {"k": 1}, {"bar": 9}))
print("setstate:", p4.args, p4.keywords, p4.__dict__, p4(20))
print("bad state:", expect_exc(lambda: getd(p4, "__setstate__")((123, (), {}, None))))
print("bad state len:", expect_exc(lambda: getd(p4, "__setstate__")((collect, ()))))
print("partial[int]:", str(_functools.partial[int]))

# Cyclic repr
p_cyc = _functools.partial(collect)
getd(p_cyc, "__setstate__")((collect, (p_cyc,), {}, None))
print("cyclic repr has ...:", "..." in repr(p_cyc))

# Subclass partial flattening & descriptor binding
sp_flat = _functools.partial(SubPartial(collect, 1, a=2), 3, b=4)
print("flat subpartial:", same(type(sp_flat), _functools.partial), same(sp_flat.func, collect), sp_flat.args, sp_flat.keywords)


class Host:
    def __init__(self, v):
        self.v = v

    bound_p = _functools.partial(lambda self, x: (self.v, x), x=42)


print("partial __get__:", Host(7).bound_p(), same(getd(Host.bound_p, "__get__")(None, Host), Host.bound_p))


print("=== 7. lru_cache & _lru_cache_wrapper ===")
for typed in (False, True):
    @functools.lru_cache(maxsize=128, typed=typed)
    def ft(*a, **kw):
        return (a, tuple(kw.items()))

    print(f"typed={typed} 1/1.0/True:", ft(1), ft(1.0), ft(True), ft.cache_info())
    ft.cache_clear()
    print(f"typed={typed} pair:", ft(1, 2), ft(1.0, 2.0), ft(True, 2), ft.cache_info())
    ft.cache_clear()
    print(f"typed={typed} kw:", ft(a=1), ft(a=1.0), ft(a=True), ft.cache_info())
    ft.cache_clear()
    print(f"typed={typed} kw order:", ft(a=1, b=2), ft(b=2, a=1), ft.cache_info())
    ft.cache_clear()
    print(f"typed={typed} pos vs kw:", ft(1, a=2), ft(1, "a", 2), ft.cache_info())
    ft.cache_clear()
    print(f"typed={typed} 1.0 then 1:", ft(1.0), ft(1), ft.cache_info())
    ft.cache_clear()
    print(f"typed={typed} 1.0 then True:", ft(1.0), ft(True), ft.cache_info())

# Bounded LRU eviction order
evict_log = []


@functools.lru_cache(maxsize=3)
def evict_f(x):
    evict_log.append(x)
    return x * 10


for x in (1, 2, 3):
    evict_f(x)
evict_f(1)  # touch 1 -> LRU is now 2
evict_f(4)  # evicts 2
evict_f(3)  # hit
evict_f(1)  # hit
evict_f(2)  # miss (was evicted), evicts 4
print("evict log:", evict_log, evict_f.cache_info(), evict_f.cache_parameters())

# Unbounded (maxsize=None / @cache) & disabled (maxsize=0 & maxsize=-5)
@functools.cache
def unb(a, b, c, d, e=0):
    return a + b + c + d + e


print("unbounded:", unb(1, 2, 3, 4), unb(1, 2, 3, 4), unb(1, 2, 3, 4, e=5), unb.cache_info(), unb.cache_parameters())


@functools.lru_cache(maxsize=0)
def zero_c(x):
    return len(x)


print("maxsize=0 unhashable ok:", zero_c([1, 2, 3]), zero_c([1, 2, 3]), zero_c.cache_info())
neg_c = _functools._lru_cache_wrapper(lambda x: x, -5, False, functools._CacheInfo)
print("maxsize=-5:", neg_c.cache_info())
bool_c = _functools._lru_cache_wrapper(lambda x: x, True, False, functools._CacheInfo)
print("maxsize=True:", bool_c.cache_info())

# Unhashable TypeError text (SymPy cacheit compatibility)
@functools.lru_cache(maxsize=8)
def uh(*a, **kw):
    return (a, kw)


for label, call in (
    ("list", lambda: uh([1, 2])),
    ("dict", lambda: uh({})),
    ("set", lambda: uh({1})),
    ("tuple_list", lambda: uh((1, [2]))),
    ("kw_list", lambda: uh(x=[1])),
):
    name, msg = expect_exc(call)
    print("unhashable", label, name, msg.startswith("unhashable type:"), msg)

# Distinct NaN keys never falsely hit
@functools.lru_cache(maxsize=8)
def nan_f(x):
    return 1


nan_f(float("nan"))
nan_f(float("nan"))
print("nan:", nan_f.cache_info())

# Exception in wrapped function counts miss and does not cache
@functools.lru_cache(maxsize=4)
def boom(x):
    if x == 0:
        raise ValueError("boom")
    return x


print("boom exc:", expect_exc(lambda: boom(0)), boom.cache_info())

# Metadata, copy, deepcopy, reduce, __get__ on methods
@functools.lru_cache(maxsize=16)
def docfn(x):
    """docstr"""
    return x + 1


print("meta:", docfn.__name__, getd(docfn, "__wrapped__")(5), same(copy.copy(docfn), docfn), same(copy.deepcopy(docfn), docfn), getd(docfn, "__reduce__")())


class Calc:
    def __init__(self, base):
        self.base = base

    @functools.lru_cache(maxsize=16)
    def add(self, x):
        return self.base + x


c1 = Calc(10)
c2 = Calc(20)
print("method cache:", c1.add(5), c2.add(5), c1.add(5), Calc.add.cache_info())
print("method __get__ None:", same(getd(Calc.add, "__get__")(None, Calc), Calc.add))

# Recursion & re-entrancy
@functools.lru_cache(maxsize=None)
def fib(n):
    if n < 2:
        return n
    return fib(n - 1) + fib(n - 2)


print("fib(30):", fib(30), fib.cache_info())


@functools.lru_cache(maxsize=2)
def rec_clear(x):
    if x == 1:
        rec_clear.cache_clear()
    return x * 10


rec_clear(2)
rec_clear(1)
print("rec_clear:", rec_clear.cache_info())

seen = [0]


@functools.lru_cache(maxsize=4)
def rec_same(x):
    seen[0] += 1
    if seen[0] == 1:
        return rec_same(x) + 1
    return 100


print("rec_same:", rec_same(5), rec_same.cache_info(), rec_same(5), rec_same.cache_info())

# Hash collision & custom __eq__
class Collide:
    def __init__(self, v):
        self.v = v

    def __hash__(self):
        return 42

    def __eq__(self, other):
        return isinstance(other, Collide) and self.v == other.v


@functools.lru_cache(maxsize=4)
def col_f(x):
    return x.v * 3


print("collide:", col_f(Collide(1)), col_f(Collide(2)), col_f(Collide(1)), col_f.cache_info())

# Many kwargs (>16)
@functools.lru_cache(maxsize=4)
def many_kw_f(**kw):
    return sum(kw.values())


mk = {f"a{i}": i for i in range(20)}
print("many_kw_lru:", many_kw_f(**mk), many_kw_f(**mk), many_kw_f.cache_info())

# Ctor validation
print("ctor no args:", expect_exc(lambda: _functools._lru_cache_wrapper()))
print("ctor non-callable:", expect_exc(lambda: _functools._lru_cache_wrapper(1, 8, False, functools._CacheInfo)))
print("ctor bad maxsize:", expect_exc(lambda: _functools._lru_cache_wrapper(docfn, "8", False, functools._CacheInfo)))


print("=== 8. multithreaded lru_cache ===")
@functools.lru_cache(maxsize=32)
def mt_bounded(x):
    return x * x + 1


@functools.lru_cache(maxsize=None)
def mt_unbounded(x):
    return x * x + 2


mt_errors = []


def worker(tid):
    try:
        for r in range(60):
            k = (tid * 7 + r) % 48
            if mt_bounded(k) != k * k + 1:
                mt_errors.append(("b", k))
            if mt_unbounded(k) != k * k + 2:
                mt_errors.append(("u", k))
            if r == 30 and tid == 0:
                _ = mt_bounded.cache_info()
    except Exception as e:
        mt_errors.append(("exc", repr(e)))


threads = [threading.Thread(target=worker, args=(i,)) for i in range(4)]
for t in threads:
    t.start()
for t in threads:
    t.join()
print("mt errors:", mt_errors, "unbounded currsize:", mt_unbounded.cache_info().currsize)
mt_bounded.cache_clear()
mt_unbounded.cache_clear()
print("mt cleared:", mt_bounded.cache_info().currsize, mt_unbounded.cache_info().currsize)
