import gc
import threading


class BaseMsg:
    tag = "base"


class MoveMsg(BaseMsg):
    tag = "move"

    def __init__(self, x, y):
        self.x = x
        self.y = y


class ClickMsg(BaseMsg):
    tag = "click"

    def __init__(self, x, y, btn):
        self.x = x
        self.y = y
        self.btn = btn


class KeyMsg(BaseMsg):
    tag = "key"

    def __init__(self, key):
        self.key = key


def dispatch_probe(msg):
    # Exercises RT_AIC_CLS_VAL inline caches for cls.__name__ and cls.__mro__,
    # which return freshly allocated rt_str_box and rt_tuple objects cached in
    # canopy_aic[]. Across GC cycles in multi-threaded mode, rt_mro_epoch_a
    # must stay synchronized with rt_mro_epoch (mro_cache_gc_clear), otherwise
    # MT IC lookups hit stale entries whose cached str/tuple was already swept.
    cls = msg.__class__
    mro = cls.__mro__
    names = []
    for c in mro:
        if issubclass(c, BaseMsg):
            names.append(f"<{c.__name__}>")
    return f"method=<{cls.__name__}.{msg.tag}>:" + ",".join(names)


def main():
    errors = []
    err_lock = threading.Lock()
    counts = {}
    cnt_lock = threading.Lock()
    stop_gc = False
    start_ev = threading.Event()

    def worker(tid):
        start_ev.wait(timeout=5.0)
        ok = 0
        try:
            for i in range(600):
                m1 = MoveMsg(tid, i)
                m2 = ClickMsg(tid, i, i % 3)
                m3 = KeyMsg(f"k{i}")
                r1 = dispatch_probe(m1)
                r2 = dispatch_probe(m2)
                r3 = dispatch_probe(m3)
                assert r1 == "method=<MoveMsg.move>:<MoveMsg>,<BaseMsg>", r1
                assert r2 == "method=<ClickMsg.click>:<ClickMsg>,<BaseMsg>", r2
                assert r3 == "method=<KeyMsg.key>:<KeyMsg>,<BaseMsg>", r3
                # Also exercise hash() / MRO cache lookups + string allocations
                h = hash(m1)
                assert isinstance(h, int)
                ok += 3
                if i % 100 == 0:
                    # Mutate an unrelated class attribute to exercise MRO epoch bumps
                    setattr(KeyMsg, "rev", i)
        except Exception as e:
            with err_lock:
                errors.append((tid, type(e).__name__, str(e)))
        with cnt_lock:
            counts[tid] = ok

    def gc_driver():
        start_ev.wait(timeout=5.0)
        while not stop_gc:
            gc.collect()

    workers = [threading.Thread(target=worker, args=(i,)) for i in range(4)]
    t_gc = threading.Thread(target=gc_driver)
    for t in workers:
        t.start()
    t_gc.start()
    start_ev.set()

    for t in workers:
        t.join()
    stop_gc = True
    t_gc.join()
    gc.collect()

    assert errors == [], errors
    assert counts == {0: 1800, 1: 1800, 2: 1800, 3: 1800}, counts
    print("mt_ic_gc_epoch OK:", sum(counts.values()))


main()
