import gc


def churn(rounds: int) -> int:
    acc = 0
    for i in range(rounds):
        tmp = [f"churn_{i}_{j}_" + ("x" * 32) for j in range(16)]
        d = {tmp[0]: (tmp[1], i), tmp[2]: [tmp[3], i]}
        acc += len(d)
    return acc


def young_tag(prefix: str, r: int, idx: int) -> str:
    return f"{prefix}_r{r}_i{idx}_" + ("q" * 40)


dead_log: list[str] = []


class Tracked:
    def __init__(self, name: str) -> None:
        self.name = name

    def __del__(self) -> None:
        dead_log.append(self.name)


# 1. Large dict (> 85 entries -> large gc_large backing buffer)
big_dict: dict[object, object] = {}
for i in range(600):
    big_dict[f"init_k_{i}"] = (i, f"init_v_{i}")

# Promote big_dict and its large entry array to OLD generation
gc.collect()
churn(350)

# Mutate existing and new keys across all cards of the old large dict
for r in range(4):
    for pos in (0, 17, 128, 255, 384, 599):
        big_dict[f"init_k_{pos}"] = [young_tag("dv", r, pos), (r, pos)]
    for k in range(20):
        nk = young_tag("dk", r, k)
        big_dict[nk] = {"v": young_tag("dnv", r, k), "r": r}
    churn(400)
    for pos in (0, 17, 128, 255, 384, 599):
        assert big_dict[f"init_k_{pos}"] == [young_tag("dv", r, pos), (r, pos)]
    for k in range(20):
        nk = young_tag("dk", r, k)
        assert big_dict[nk] == {"v": young_tag("dnv", r, k), "r": r}

# Bulk dict copy / dict(src) / update with and without tombstones
for i in range(50, 150):
    del big_dict[f"init_k_{i}"]
copy_tomb = big_dict.copy()
ctor_tomb = dict(big_dict)
assert copy_tomb == big_dict
assert ctor_tomb == big_dict
assert list(copy_tomb.keys()) == list(big_dict.keys())
assert list(ctor_tomb.keys()) == list(big_dict.keys())

# Dense dict (no tombstones) fast-copy path + resize across large boundaries
dense_src = {f"dense_{i}": (i, young_tag("ds", 0, i)) for i in range(300)}
gc.collect()
dense_c1 = dict(dense_src)
dense_c2 = dense_src.copy()
dense_upd: dict[object, object] = {}
dense_upd.update(dense_src)
churn(350)
assert dense_c1 == dense_src
assert dense_c2 == dense_src
assert dense_upd == dense_src
assert list(dense_c1.keys()) == list(dense_src.keys())

# Resize old large dict to > 1500 entries and keep mutating after promotion
for i in range(1000):
    big_dict[f"grow_{i}"] = (i, young_tag("gr", 0, i))
gc.collect()
for i in (0, 333, 777, 999):
    big_dict[f"grow_{i}"] = young_tag("gr_after", 1, i)
churn(400)
for i in (0, 333, 777, 999):
    assert big_dict[f"grow_{i}"] == young_tag("gr_after", 1, i)

# 2. Large list (> 256 items -> large gc_large backing buffer)
big_list: list[object] = [f"item_{i}" for i in range(900)]
gc.collect()
churn(350)

for r in range(3):
    for pos in (0, 1, 127, 256, 512, 899):
        big_list[pos] = (young_tag("lv", r, pos), pos)
    big_list.append(young_tag("la", r, 0))
    big_list.extend([young_tag("le", r, j) for j in range(12)])
    big_list.insert(5, young_tag("li", r, 5))
    churn(400)
    assert big_list[5] == young_tag("li", r, 5)
    assert big_list[-1] == young_tag("le", r, 11)
    assert big_list[0] == (young_tag("lv", r, 0), 0)

# Splice, delslice, reverse, sort on old large list
gc.collect()
big_list[10:20] = [young_tag("sp", 0, j) for j in range(15)]
del big_list[300:320:2]
big_list.reverse()
churn(400)
assert young_tag("sp", 0, 7) in big_list

sort_list: list[str] = [f"k_{999 - i:04d}" for i in range(600)]
gc.collect()
sort_list[0] = young_tag("s0", 0, 0)
sort_list[599] = young_tag("s9", 0, 599)
sort_list.sort()
churn(400)
assert sort_list[-1] == young_tag("s9", 0, 599)
assert sort_list[-2] == young_tag("s0", 0, 0)

# 3. Large set (> 128 slots -> large gc_large backing buffer)
big_set: set[object] = {f"sinit_{i}" for i in range(300)}
gc.collect()
churn(350)

for r in range(3):
    # Create tombstones, then insert young objects into old large set
    for j in range(20):
        big_set.discard(f"sinit_{r * 20 + j}")
    added = [young_tag("st", r, j) for j in range(30)]
    for x in added:
        big_set.add(x)
    big_set.update({young_tag("su", r, j) for j in range(15)})
    churn(400)
    for x in added:
        assert x in big_set
    for j in range(15):
        assert young_tag("su", r, j) in big_set

# Resize large set across large boundary
big_set.update(young_tag("sgrow", 0, j) for j in range(700))
gc.collect()
big_set.add(young_tag("safter", 1, 0))
churn(400)
assert young_tag("safter", 1, 0) in big_set

# 4. Large eval() tuple literal (> 256 items -> exact large RT_GCK_TUPLE)
def mk_eval_elem(i: int) -> str:
    if i % 40 == 0:
        churn(30)
    return f"ev_{i}_" + ("e" * 24)


expr = "(" + ", ".join(f"mk_eval_elem({i})" for i in range(360)) + ")"
ev_tup = eval(expr)
churn(400)
gc.collect()
churn(400)
assert len(ev_tup) == 360
assert ev_tup[0] == "ev_0_" + ("e" * 24)
assert ev_tup[180] == "ev_180_" + ("e" * 24)
assert ev_tup[359] == "ev_359_" + ("e" * 24)

# 5. Verify dead objects removed from old large containers ARE still collected
def seed_dead_in_large() -> tuple[dict[int, object], list[object], set[object]]:
    d: dict[int, object] = {i: i for i in range(300)}
    lst: list[object] = [i for i in range(400)]
    st: set[object] = {i for i in range(250)}
    gc.collect()
    d[150] = Tracked("dead_dict_val")
    lst[200] = Tracked("dead_list_val")
    t_set = Tracked("dead_set_val")
    st.add(t_set)
    # Remove references from the old large containers
    d[150] = "replaced"
    lst[200] = "replaced"
    st.discard(t_set)
    return d, lst, st


kept_d, kept_l, kept_s = seed_dead_in_large()
churn(200)
gc.collect()
# Verify live containers intact and all 3 dead Tracked instances finalized
assert kept_d[150] == "replaced"
assert kept_l[200] == "replaced"
assert len(kept_s) == 250
assert sorted(dead_log) == ["dead_dict_val", "dead_list_val", "dead_set_val"]

print("gc_large_container_wb OK:", len(big_dict), len(big_list), len(big_set), len(ev_tup), len(dead_log))
