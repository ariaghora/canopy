import _thread
import collections
from concurrent.futures.thread import ThreadPoolExecutor
from concurrent.futures._base import as_completed
import queue
import threading
import time

# 1. _thread core primitives
main_id = _thread.get_ident()
main_native = _thread.get_native_id()
assert main_id == _thread._get_main_thread_ident()
assert isinstance(main_id, int) and main_id != 0
assert isinstance(main_native, int) and main_native != 0
assert isinstance(_thread.daemon_threads_allowed(), bool)
assert _thread._count() == 0

old_ss = _thread.stack_size()
assert old_ss >= 0

# _thread.start_new_thread + Lock + _thread.exit
lk = _thread.allocate_lock()
raw_results = []
done_lk = _thread.allocate_lock()
done_lk.acquire()

def raw_worker(val):
    tid = _thread.get_ident()
    with lk:
        raw_results.append((val, tid != main_id, _thread.get_native_id() != main_native))
    done_lk.release()
    _thread.exit()
    raw_results.append(("UNREACHABLE", False, False))

tid_ret = _thread.start_new_thread(raw_worker, (77,))
assert isinstance(tid_ret, int) and tid_ret != main_id
done_lk.acquire()
assert raw_results == [(77, True, True)]

# _thread.start_joinable_thread + _ThreadHandle
jres = []
def joinable_fn():
    jres.append(_thread.get_ident() != main_id)

h = _thread.start_joinable_thread(joinable_fn)
assert isinstance(h.ident, int) and h.ident != main_id
h.join()
assert h.is_done() is True
assert jres == [True]

# _thread._local isolation across threads
tloc = _thread._local()
tloc.tag = "main"
loc_seen = {}
loc_lock = _thread.allocate_lock()

def loc_worker(i, bar):
    assert not hasattr(tloc, "tag")
    tloc.tag = f"w{i}"
    bar.wait()
    val = tloc.tag
    del tloc.tag
    gone = not hasattr(tloc, "tag")
    with loc_lock:
        loc_seen[i] = (val, gone)

bar_loc = threading.Barrier(4)
ts = [threading.Thread(target=loc_worker, args=(i, bar_loc)) for i in range(4)]
for t in ts:
    t.start()
for t in ts:
    t.join()
assert tloc.tag == "main"
assert loc_seen == {0: ("w0", True), 1: ("w1", True), 2: ("w2", True), 3: ("w3", True)}
print("1. _thread core OK")

# 2. threading primitives: Lock, RLock, Event, Semaphore, Barrier, Condition, Timer, local
ev = threading.Event()
sem = threading.Semaphore(2)
rlk = threading.RLock()
bar = threading.Barrier(4)
cond = threading.Condition()
tlocal = threading.local()
tlocal.owner = "main"

barrier_ids = []
shared_counter = [0]
cond_items = []

def prim_worker(idx):
    tlocal.owner = f"t{idx}"
    assert threading.current_thread().ident != threading.main_thread().ident
    ev.wait(timeout=5.0)
    with sem:
        with rlk:
            with rlk:
                shared_counter[0] += idx + 1
    bi = bar.wait()
    with cond:
        barrier_ids.append(bi)
        cond_items.append((idx, tlocal.owner))
        cond.notify_all()

workers = [threading.Thread(target=prim_worker, args=(i,), name=f"W{i}") for i in range(4)]
for w in workers:
    w.start()
ev.set()
with cond:
    while len(cond_items) < 4:
        cond.wait(timeout=5.0)
for w in workers:
    w.join()

assert shared_counter[0] == 10
assert sorted(barrier_ids) == [0, 1, 2, 3]
assert sorted(cond_items) == [(0, "t0"), (1, "t1"), (2, "t2"), (3, "t3")]
assert tlocal.owner == "main"

timer_done = threading.Event()
timer_val = []
tmr = threading.Timer(0.02, lambda x: (timer_val.append(x), timer_done.set()), args=("fired",))
tmr.start()
assert timer_done.wait(timeout=5.0)
tmr.join()
assert timer_val == ["fired"]
print("2. threading primitives OK")

# 3. queue.Queue multi-producer / multi-consumer
q = queue.Queue(maxsize=16)
consumed = []
cons_lock = threading.Lock()

def producer(pid):
    for j in range(50):
        q.put(pid * 1000 + j)

def consumer():
    local_sum = 0
    while True:
        item = q.get()
        if item is None:
            q.task_done()
            break
        local_sum += item
        q.task_done()
    with cons_lock:
        consumed.append(local_sum)

prods = [threading.Thread(target=producer, args=(p,)) for p in range(4)]
conss = [threading.Thread(target=consumer) for _ in range(4)]
for c in conss:
    c.start()
for p in prods:
    p.start()
for p in prods:
    p.join()
for _ in conss:
    q.put(None)
q.join()
for c in conss:
    c.join()

expected_sum = sum(p * 1000 + j for p in range(4) for j in range(50))
assert sum(consumed) == expected_sum
print("3. queue.Queue OK:", sum(consumed))

# 4. concurrent.futures.ThreadPoolExecutor
def sq(x):
    return x * x

def fail_fn(x):
    raise ValueError(f"boom {x}")

with ThreadPoolExecutor(max_workers=4) as ex:
    mapped = list(ex.map(sq, range(20)))
    assert mapped == [i * i for i in range(20)]
    futs = [ex.submit(sq, i) for i in range(10)]
    got = sorted(f.result() for f in as_completed(futs))
    assert got == [i * i for i in range(10)]
    bad = ex.submit(fail_fn, 9)
    try:
        bad.result()
        assert False, "expected ValueError"
    except ValueError as e:
        assert str(e) == "boom 9"
print("4. ThreadPoolExecutor OK")

# 5. Concurrent lock-free-from-Python mutations on shared dict / list / set / deque
shared_dict = {}
shared_list = []
shared_set = set()
shared_dq = collections.deque()

class Item:
    def __init__(self, a, b):
        self.a = a
        self.b = b

def mutate_worker(tid):
    for i in range(150):
        shared_dict[(tid, i)] = tid * 1000 + i
        shared_list.append(tid * 1000 + i)
        shared_set.add(tid * 1000 + i)
        shared_dq.append(tid * 1000 + i)
        it = Item(tid, i)
        it.c = tid + i
        assert it.a == tid and it.b == i and it.c == tid + i

mthreads = [threading.Thread(target=mutate_worker, args=(t,)) for t in range(4)]
for t in mthreads:
    t.start()
for t in mthreads:
    t.join()

expected_vals = sorted(t * 1000 + i for t in range(4) for i in range(150))
assert len(shared_dict) == 600
assert sorted(shared_dict.values()) == expected_vals
assert sorted(shared_list) == expected_vals
assert sorted(shared_set) == expected_vals
assert sorted(shared_dq) == expected_vals
print("5. concurrent containers OK:", len(shared_dict), len(shared_list), len(shared_set), len(shared_dq))

# 6. Tight while-loop flag visibility across threads
stop_flag = False
spin_started = threading.Event()
spin_done = threading.Event()

def spinner():
    spin_started.set()
    n = 0
    while not stop_flag:
        n += 1
    spin_done.set()

st = threading.Thread(target=spinner)
st.start()
spin_started.wait(timeout=5.0)
time.sleep(0.01)
stop_flag = True
assert spin_done.wait(timeout=5.0)
st.join()
print("6. spin visibility OK")
