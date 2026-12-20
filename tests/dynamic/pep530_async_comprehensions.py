import asyncio


async def arange(n, log=None, tag=""):
    for i in range(n):
        await asyncio.sleep(0)
        if log is not None:
            log.append((tag, i))
        yield i


async def dbl(x, log=None):
    await asyncio.sleep(0)
    if log is not None:
        log.append(("dbl", x))
    return x * 2


async def is_even(x):
    await asyncio.sleep(0)
    return x % 2 == 0


async def apairs():
    for item in [(1, 2, 3, 4), (5, 6, 7), (8, 9)]:
        await asyncio.sleep(0)
        yield item


async def test_basic_async_comps():
    xs = [x async for x in arange(5)]
    print("list:", xs)
    xs_filt = [x * 10 async for x in arange(6) if x % 2 == 0]
    print("list_filt:", xs_filt)
    xs_afilt = [await dbl(x) async for x in arange(6) if await is_even(x)]
    print("list_afilt:", xs_afilt)

    s = {x % 3 async for x in arange(7)}
    print("set:", sorted(s))

    d = {x: await dbl(x) async for x in arange(4)}
    print("dict:", d)

    # Dict key-before-value evaluation order
    order = []
    async def rec(tag, v):
        await asyncio.sleep(0)
        order.append((tag, v))
        return v
    d2 = {await rec("k", x): await rec("v", x * 10) async for x in arange(3)}
    print("dict_order:", d2, order)


async def test_await_in_sync_for():
    # Regular `for` clauses that become async due to `await` in elt/key/val/cond/inner-iter
    r1 = [await dbl(x) for x in range(4)]
    print("sync_for_await_elt:", r1)
    r2 = [x for x in range(6) if await is_even(x)]
    print("sync_for_await_cond:", r2)
    r3 = {k: await dbl(k) for k in range(3) if await is_even(k)}
    print("sync_dict_await:", r3)
    r4 = {await dbl(x) for x in range(4)}
    print("sync_set_await:", sorted(r4))

    async def get_list(n):
        await asyncio.sleep(0)
        return list(range(n))

    r5 = [x for x in await get_list(4)]
    print("await_iter0:", r5)
    r6 = [(i, j) for i in range(1, 4) for j in await get_list(i)]
    print("await_inner_iter:", r6)


async def test_mixed_clauses_and_unpacking():
    # sync for then async for
    m1 = [(x, y) for x in range(2) async for y in arange(3) if await is_even(x + y)]
    print("sync_then_async:", m1)
    # async for then sync for
    m2 = [(x, y) async for x in arange(3) for y in range(2) if (x + y) % 2 == 1]
    print("async_then_sync:", m2)
    # tuple and starred unpacking
    u1 = [(a, mid, b) async for a, *mid, b in apairs()]
    print("unpack:", u1)


def make_agen_in_sync_def(n, mult):
    # PEP 530: async genexp is valid inside a synchronous def
    return (x * mult async for x in arange(n) if x != 1)


def make_await_gen_in_sync_def(xs):
    return (await dbl(x) for x in xs)


def make_eager_iter_gen(log):
    def get_aiter():
        log.append("eval_outer")
        return arange(3, log, "yield")
    return (x async for x in get_aiter())


async def test_async_genexps():
    g = make_agen_in_sync_def(5, 3)
    print("agen_type:", type(g).__name__)
    out = [v async for v in g]
    print("agen_sync_def:", out)

    g2 = make_await_gen_in_sync_def([2, 4, 6])
    print("await_gen_type:", type(g2).__name__)
    out2 = []
    async for v in g2:
        out2.append(v)
    print("await_gen_vals:", out2)

    # Eager evaluation of outermost iterable + lazy body evaluation
    log = []
    g3 = make_eager_iter_gen(log)
    print("after_create:", list(log))
    v0 = await g3.__anext__()
    print("after_first:", v0, list(log))
    await g3.aclose()
    try:
        await g3.__anext__()
    except StopAsyncIteration:
        print("after_aclose: stopped")

    # asend / athrow
    g4 = (x * 10 async for x in arange(4))
    first = await g4.asend(None)
    second = await g4.asend(None)
    print("asend:", first, second)
    try:
        await g4.athrow(ValueError("boom"))
    except ValueError as e:
        print("athrow_caught:", str(e))


async def test_nested_and_closures():
    scale = 100
    # Nested async comp inside async comp
    mat = [[x + y + scale async for y in arange(2)] async for x in arange(3)]
    print("nested_async_comp:", mat)

    # Outer sync genexp yielding inner async genexp
    g_outer = ((await dbl(y) for y in range(x)) for x in range(1, 4))
    print("outer_sync_inner_async_type:", type(g_outer).__name__)
    res = []
    for inner in g_outer:
        print("inner_type:", type(inner).__name__)
        res.append([v async for v in inner])
    print("outer_sync_inner_async:", res)

    # Outer async genexp yielding inner sync genexp (iter0 awaited in outer)
    async def make_sub(n):
        await asyncio.sleep(0)
        return range(n)
    g_outer2 = ((y for y in await make_sub(x)) for x in range(1, 4))
    print("outer_async_inner_sync_type:", type(g_outer2).__name__)
    res2 = [list(inner) async for inner in g_outer2]
    print("outer_async_inner_sync:", res2)

    # Async comp inside async genexp created in sync def
    def sync_wrap():
        return ([await dbl(y) for y in range(x)] for x in range(1, 4))
    w = sync_wrap()
    print("sync_wrap_type:", type(w).__name__)
    print("sync_wrap_vals:", [v async for v in w])


async def test_walrus_scoping():
    last = -1
    vals = [(last := x * 2) async for x in arange(4)]
    print("walrus_async_comp:", vals, "last:", last)

    # 0 iterations leaves walrus target unbound
    async def zero_iter():
        ys = [(z := x) async for x in arange(0)]
        try:
            return (ys, z)
        except UnboundLocalError:
            return (ys, "unbound")
    print("walrus_zero:", await zero_iter())

    # Walrus in async genexp inside sync def binds in sync def's scope
    def sync_walrus():
        seen = 0
        gen = ((seen := x + 10) async for x in arange(3))
        async def drive():
            items = [v async for v in gen]
            return items, seen
        return drive()
    print("walrus_sync_def_agen:", await sync_walrus())


async def test_exceptions():
    async def failing_aiter():
        yield 1
        await asyncio.sleep(0)
        raise RuntimeError("aiter_fail")

    try:
        _ = [x async for x in failing_aiter()]
    except RuntimeError as e:
        print("exc_aiter:", str(e))

    async def failing_elt(x):
        if x == 2:
            raise KeyError("bad2")
        return x

    try:
        _ = [await failing_elt(x) for x in range(4)]
    except KeyError as e:
        print("exc_elt:", str(e))


# Module-level async generator expression
MOD_AGEN = (x * 5 async for x in arange(3))


async def main():
    await test_basic_async_comps()
    await test_await_in_sync_for()
    await test_mixed_clauses_and_unpacking()
    await test_async_genexps()
    await test_nested_and_closures()
    await test_walrus_scoping()
    await test_exceptions()
    print("mod_agen:", type(MOD_AGEN).__name__, [v async for v in MOD_AGEN])


asyncio.run(main())
