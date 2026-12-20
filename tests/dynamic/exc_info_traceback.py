import asyncio
import sys
import threading
import traceback
import types


def helper_check_exc(expected_type, expected_msg):
    t, v, tb = sys.exc_info()
    assert t == expected_type
    assert v is not None
    assert str(v) == expected_msg
    assert tb is not None
    assert tb == v.__traceback__
    assert isinstance(tb, types.TracebackType)
    assert isinstance(tb.tb_frame, types.FrameType)
    assert isinstance(tb.tb_frame.f_code, types.CodeType)
    assert isinstance(tb.tb_lineno, int)
    assert isinstance(tb.tb_lasti, int)
    assert isinstance(tb.tb_frame.f_code.co_filename, str)
    assert isinstance(tb.tb_frame.f_code.co_name, str)
    pos = next(iter(tb.tb_frame.f_code.co_positions()))
    assert isinstance(pos, tuple) and len(pos) == 4
    assert sys.exception() == v
    return True


def test_basic_and_traceback_api():
    assert sys.exc_info() == (None, None, None)
    assert sys.exception() is None

    fresh = ValueError("not raised yet")
    assert fresh.__traceback__ is None

    try:
        1 / 0
    except ZeroDivisionError as e:
        assert helper_check_exc(ZeroDivisionError, "division by zero")
        t, v, tb = sys.exc_info()
        assert t == ZeroDivisionError
        assert v == e
        assert tb is not None
        assert tb == e.__traceback__

        # walk_tb and format_exc must work with the active traceback
        walked = list(traceback.walk_tb(tb))
        assert len(walked) >= 1
        fmt = traceback.format_exc()
        assert "ZeroDivisionError" in fmt

        # __traceback__ mutation reflects live in sys.exc_info()
        e.__traceback__ = None
        assert e.__traceback__ is None
        assert sys.exc_info()[2] is None

        # with_traceback restores it and returns self
        ret = e.with_traceback(tb)
        assert ret == e
        assert e.__traceback__ == tb
        assert sys.exc_info()[2] == tb

        # Type and cycle validation on __traceback__ / with_traceback / tb_next
        bad_wtb = False
        try:
            e.with_traceback(123)
        except TypeError:
            bad_wtb = True
        assert bad_wtb

        bad_set = False
        try:
            e.__traceback__ = 123
        except TypeError:
            bad_set = True
        assert bad_set

        bad_next = False
        try:
            tb.tb_next = 123
        except TypeError:
            bad_next = True
        assert bad_next

        loop_err = False
        try:
            tb.tb_next = tb
        except ValueError:
            loop_err = True
        assert loop_err

        # Nested try/except restores outer exc_info after inner handler exits
        try:
            raise KeyError("inner")
        except KeyError as inner_e:
            assert sys.exc_info()[0] == KeyError
            assert sys.exc_info()[1] == inner_e
            assert sys.exc_info()[2] is not None
        assert sys.exc_info()[0] == ZeroDivisionError
        assert sys.exc_info()[1] == e
        assert sys.exc_info()[2] == tb

        traceback.clear_frames(tb)

    assert sys.exc_info() == (None, None, None)
    assert sys.exception() is None

    # Raising an exception after with_traceback(None) attaches a fresh traceback
    e2 = ValueError("reraise-none-tb").with_traceback(None)
    assert e2.__traceback__ is None
    try:
        raise e2
    except ValueError as caught:
        assert caught.__traceback__ is not None
        assert sys.exc_info()[2] == caught.__traceback__

    print("basic_tb OK")


def test_generators_and_coroutines():
    # Generator created outside except, resumed inside except
    def g1():
        yield (sys.exc_info()[0], sys.exc_info()[2] is not None)
        yield (sys.exc_info()[0], sys.exc_info()[2] is not None)

    it = g1()
    assert next(it) == (None, False)
    try:
        raise ValueError("outer-gen")
    except ValueError:
        assert next(it) == (ValueError, True)
    assert sys.exc_info() == (None, None, None)

    # Generator catches own exception, yields, resumed outside, then exits into outer except
    def g2():
        try:
            raise RuntimeError("own-gen")
        except RuntimeError:
            yield (sys.exc_info()[0], sys.exc_info()[2] is not None)
            yield (sys.exc_info()[0], sys.exc_info()[2] is not None)
        yield (sys.exc_info()[0], sys.exc_info()[2] is not None)

    it2 = g2()
    assert next(it2) == (RuntimeError, True)
    assert sys.exc_info() == (None, None, None)
    assert next(it2) == (RuntimeError, True)
    try:
        raise KeyError("outer2")
    except KeyError:
        assert next(it2) == (KeyError, True)

    # yield from inside except
    def inner():
        yield (sys.exc_info()[0], sys.exc_info()[2] is not None)

    def outer():
        yield from inner()

    try:
        raise ZeroDivisionError("yf")
    except ZeroDivisionError:
        assert list(outer()) == [(ZeroDivisionError, True)]

    # Bare raise inside generator resumed inside except
    def g3():
        yield 1
        raise

    it3 = g3()
    assert next(it3) == 1
    caught_reraise = None
    try:
        raise ValueError("gen-reraise")
    except ValueError:
        try:
            next(it3)
        except ValueError as e:
            caught_reraise = str(e)
    assert caught_reraise == "gen-reraise"

    # Coroutine awaited inside except, and await inside except
    async def ac_check():
        t, v, tb = sys.exc_info()
        return (t, str(v) if v is not None else "", tb is not None)

    async def coro_main():
        try:
            raise ValueError("async-exc")
        except ValueError as e:
            r1 = await ac_check()
            await asyncio.sleep(0)
            t, v, tb = sys.exc_info()
            return (r1, t == ValueError, v == e, tb is not None and tb == e.__traceback__)

    res = asyncio.run(coro_main())
    assert res == ((ValueError, "async-exc", True), True, True, True), res
    print("gen_coro_tb OK")


def test_thread_isolation():
    b = threading.Barrier(3)
    results = {}
    rlock = threading.Lock()

    def worker(kind):
        if kind == "val":
            try:
                raise ValueError("t-val")
            except ValueError as e:
                b.wait(timeout=5.0)
                t, v, tb = sys.exc_info()
                ok = (t == ValueError and v == e and tb is not None and isinstance(tb, types.TracebackType))
                with rlock:
                    results[kind] = ok
        elif kind == "key":
            try:
                raise KeyError("t-key")
            except KeyError as e:
                b.wait(timeout=5.0)
                t, v, tb = sys.exc_info()
                ok = (t == KeyError and v == e and tb is not None and isinstance(tb, types.TracebackType))
                with rlock:
                    results[kind] = ok
        else:
            b.wait(timeout=5.0)
            ok = (sys.exc_info() == (None, None, None) and sys.exception() is None)
            with rlock:
                results[kind] = ok

    ts = [threading.Thread(target=worker, args=(k,)) for k in ("val", "key", "none")]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    assert results == {"val": True, "key": True, "none": True}, results
    print("thread_tb OK")


test_basic_and_traceback_api()
test_generators_and_coroutines()
test_thread_isolation()
