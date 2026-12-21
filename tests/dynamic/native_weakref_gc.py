import gc
import threading
import weakref


class Box:
    def __init__(self, v):
        self.v = v


def top_fn(x):
    return x + 1


# 1. Live -> dead clearing, callback dispatch, __callback__, cached hash, dead eq/ne
cb_events = []


def make_pair():
    a = Box(10)
    r_cb = weakref.ref(a, lambda w: cb_events.append((w() is None, getattr(w, "__callback__") is None)))
    r_plain = weakref.ref(a)
    h = hash(r_cb)
    alive_eq = (r_cb == r_plain, r_cb != r_plain, r_cb() is a, getattr(r_cb, "__callback__") is not None)
    return r_cb, r_plain, h, alive_eq


r_cb, r_plain, saved_h, alive_eq = make_pair()
print("alive:", alive_eq)
gc.collect()
gc.collect()
print("dead:", r_cb() is None, r_plain() is None, getattr(r_cb, "__callback__") is None, cb_events)
print("dead_hash_cached:", hash(r_cb) == saved_h)
try:
    hash(r_plain)
    print("dead_hash_unhashed: ERROR")
except TypeError as e:
    print("dead_hash_unhashed:", str(e))
print("dead_eq:", r_cb == r_cb, r_cb == r_plain, r_cb != r_plain, r_plain == r_plain)


# 2. Callback is NOT fired if the weakref itself is collected before/with its referent
dead_ref_cb = []


def make_unreferenced_weakref():
    x = Box(99)
    _r = weakref.ref(x, lambda w: dead_ref_cb.append(1))


make_unreferenced_weakref()
gc.collect()
gc.collect()
print("dead_ref_not_fired:", len(dead_ref_cb) == 0)


# 3. Exception inside one weakref callback does not crash or skip other callbacks
after_exc_cb = []


def bad_cb(w):
    raise RuntimeError("boom in weakref callback")


def make_exc_callbacks():
    a = Box(1)
    b = Box(2)
    r1 = weakref.ref(a, bad_cb)
    r2 = weakref.ref(b, lambda w: after_exc_cb.append(w() is None))
    return r1, r2


er1, er2 = make_exc_callbacks()
gc.collect()
gc.collect()
print("after_exc_cb:", er1() is None, er2() is None, after_exc_cb)


# 4. WeakKeyDictionary reclaims dead keys (single + bulk churn)
wkd = weakref.WeakKeyDictionary()
kept_key = Box(777)
wkd[kept_key] = "keep"


def churn_wkd():
    for i in range(400):
        k = Box(i)
        wkd[k] = i


churn_wkd()
gc.collect()
gc.collect()
print("wkd:", len(wkd), wkd[kept_key])


# 5. WeakValueDictionary (KeyedRef + _remove_dead_weakref), including key overwrite
wvd = weakref.WeakValueDictionary()
kept_val = Box(888)
wvd["keep"] = kept_val


def churn_wvd():
    for i in range(300):
        wvd[f"k{i}"] = Box(i)
    # Overwrite a key with a live object before GC so stale dead callback must not delete it
    wvd["reused"] = Box(1)
    wvd["reused"] = kept_val


churn_wvd()
gc.collect()
gc.collect()
print("wvd:", len(wvd), wvd["keep"].v, wvd["reused"].v)


# 6. WeakSet and weakref.finalize
ws = weakref.WeakSet()
ws.add(kept_key)
fin_log = []


def churn_ws_fin():
    for i in range(200):
        ws.add(Box(i))
    t = Box(42)
    weakref.finalize(t, lambda n: fin_log.append(n), 42)


churn_ws_fin()
gc.collect()
gc.collect()
print("ws_fin:", len(ws), kept_key in ws, fin_log)


# 7. Static/module-level class and function weakrefs must never be falsely cleared
r_cls = weakref.ref(Box)
r_fn = weakref.ref(top_fn)
gc.collect()
gc.collect()
print("static_alive:", r_cls() is Box, r_fn() is top_fn, r_fn()(5))


# 8. Multi-threaded weakref + GC churn
mt_ok = [True]


def mt_worker(tid):
    local_wkd = weakref.WeakKeyDictionary()
    keep = Box(tid)
    local_wkd[keep] = tid
    for i in range(150):
        tmp = Box(i)
        local_wkd[tmp] = i
        if i % 50 == 0:
            gc.collect()
    gc.collect()
    if keep not in local_wkd or local_wkd[keep] != tid:
        mt_ok[0] = False


threads = [threading.Thread(target=mt_worker, args=(t,)) for t in range(4)]
for t in threads:
    t.start()
for t in threads:
    t.join()
gc.collect()
print("mt_ok:", mt_ok[0])
