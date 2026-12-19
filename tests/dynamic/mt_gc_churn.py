import collections
import gc
import threading
import time


class Node:
    def __init__(self, tid, seq):
        self.tid = tid
        self.seq = seq
        self.payload = [seq, seq + 1, f"n_{tid}_{seq}"]


def main():
    stop_spin = False
    spin_ready = threading.Event()
    wait_ev = threading.Event()
    shared_dict = {}
    shared_list = []
    shared_dq = collections.deque()
    checksums = {}
    cs_lock = threading.Lock()

    def allocator(tid):
        kept = []
        acc = 0
        for i in range(400):
            # Allocate ephemeral garbage and some surviving objects
            tmp = {f"tmp_{j}": [j, tid, i] for j in range(6)}
            acc += len(tmp)
            node = Node(tid, i)
            node.extra = (tid, i * 2)
            if i % 8 == 0:
                kept.append(node)
                shared_dict[(tid, i)] = node.extra
                shared_list.append(tid * 1000 + i)
                shared_dq.append(tid * 1000 + i)
            if i % 80 == 0 and tid == 0:
                gc.collect()
        # Verify surviving objects were not corrupted by concurrent GC cycles
        for k_idx, node in enumerate(kept):
            seq = k_idx * 8
            assert node.tid == tid
            assert node.seq == seq
            assert node.payload == [seq, seq + 1, f"n_{tid}_{seq}"]
            assert node.extra == (tid, seq * 2)
        with cs_lock:
            checksums[tid] = (acc, len(kept))

    def sleeper():
        for _ in range(5):
            time.sleep(0.005)
        wait_ev.wait(timeout=5.0)

    def spinner():
        spin_ready.set()
        n = 0
        while not stop_spin:
            n += 1
        return n

    t_sleep = threading.Thread(target=sleeper)
    t_spin = threading.Thread(target=spinner)
    t_allocs = [threading.Thread(target=allocator, args=(i,)) for i in range(4)]

    t_sleep.start()
    t_spin.start()
    spin_ready.wait(timeout=5.0)
    for t in t_allocs:
        t.start()

    for _ in range(3):
        time.sleep(0.005)
        gc.collect()

    for t in t_allocs:
        t.join()

    stop_spin = True
    wait_ev.set()
    t_spin.join()
    t_sleep.join()

    gc.collect()

    assert checksums == {0: (2400, 50), 1: (2400, 50), 2: (2400, 50), 3: (2400, 50)}
    assert len(shared_dict) == 200
    assert len(shared_list) == 200
    assert len(shared_dq) == 200
    print("mt_gc_churn OK:", len(shared_dict), len(shared_list), len(shared_dq))


main()
