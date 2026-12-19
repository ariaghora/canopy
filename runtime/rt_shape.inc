/* canopy runtime: V8/PyPy-style Hidden Classes (Shapes) and compact instance attribute bags.
 * Plain ISO C11. Included by runtime/rt_obj.c between rt_name_cls.inc and rt_inst.inc.
 *
 * Every instance's `ob->extra` is either:
 *   - NULL (zero dynamic attributes; `sizeof(rt_obj) == 16`), or
 *   - an `rt_shape_bag *` allocated in GC Pool 0 with `RT_GCK_TUPLE` (exact `rt_val` tracing):
 *       * Shape mode: `bag->shape != &rt_shape_dict_mode`, `bag->cap` inline `rt_val` slots in
 *         `bag->slots[]`, with live values in `[0 .. bag->shape->nslots - 1]` and unused tail
 *         zeroed (NaN-boxed int 0, non-pointer).
 *       * Dict mode:  `bag->shape == &rt_shape_dict_mode`, `bag->cap == 1`,
 *         `bag->slots[0] = rt_val_dict(d)`. Used when an instance deletes an attribute (`delattr`),
 *         exposes/replaces a live `ob.__dict__`, or hits the shape depth/branch/total safety cap.
 *
 * Shape nodes (`rt_shape`) form a permanent, immutable transition tree rooted at `rt_shape_root`,
 * allocated from chunked plain-C arenas (zero GC heap pressure, never collected). Shapes only
 * reference interned `const rt_name *` (permanently rooted in `name_tab`) and other shapes, so
 * `bag->shape` and static IC `e->shape` / `e->next_shape` pointers never dangle. */

#define RT_SHAPE_MAX_SLOTS        64u
#define RT_SHAPE_MAX_BRANCH       64u
#define RT_SHAPE_ROOT_MAX_BRANCH  1024u
#define RT_SHAPE_MAX_TOTAL        65536u
#define RT_SHAPE_ARENA_CHUNK      256u
#define RT_SHAPE_ID_EMPTY         0u
#define RT_SHAPE_ID_DICT          1u

typedef struct {
    const rt_name *name;
    rt_shape *child;
} rt_shape_edge;

typedef struct {
    const rt_name *name;
    int32_t slot_idx;
} rt_shape_idx_ent;

struct rt_shape {
    uint32_t id;               /* 0 = empty, 1 = dict-mode sentinel, >= 2 = immutable shape */
    uint32_t nslots;
    int32_t slot_idx;
    uint8_t is_dict_mode;
    atomic_uchar idx_state;    /* 0..3: lookup counter before building idx; 0xFF: idx built */
    uint16_t edge_len;
    uint16_t edge_cap;
    uint16_t idx_cap;
    rt_shape *parent;
    const rt_name *name;
    const rt_name *child0_name;
    rt_shape *child0;
    rt_shape_edge *edges;
    rt_shape_idx_ent *idx;
};

typedef struct rt_shape_bag {
    int64_t cap;             /* exact match for rt_tuple.len at offset 0 */
    rt_shape *shape;         /* exact match for rt_tuple.py_hash at offset 8 */
    rt_val slots[];          /* exact match for rt_tuple.items[] at offset 16 */
} rt_shape_bag;

_Static_assert(sizeof(rt_obj) == 16, "rt_obj must stay 16 bytes");
_Static_assert(sizeof(rt_attr_ic) == 128, "rt_attr_ic must fit in 2 cache lines (128 bytes)");
_Static_assert(sizeof(rt_setattr_ic) == 128, "rt_setattr_ic must fit in 2 cache lines (128 bytes)");
_Static_assert(sizeof(rt_call_ic) == 128, "rt_call_ic must fit in 2 cache lines (128 bytes)");
_Static_assert(offsetof(rt_shape_bag, cap) == offsetof(rt_tuple, len), "rt_shape_bag.cap must match rt_tuple.len");
_Static_assert(offsetof(rt_shape_bag, slots) == offsetof(rt_tuple, items), "rt_shape_bag.slots must match rt_tuple.items");

static rt_shape rt_shape_root      = { RT_SHAPE_ID_EMPTY, 0u, -1, 0u, 0u, 0u, 0u, 0u, NULL, NULL, NULL, NULL, NULL, NULL };
static rt_shape rt_shape_dict_mode = { RT_SHAPE_ID_DICT,  0u, -1, 1u, 0u, 0u, 0u, 0u, NULL, NULL, NULL, NULL, NULL, NULL };

static rt_shape *shape_arena_cur;
static uint32_t shape_arena_used;
static uint32_t shape_total_count;

static rt_shape *shape_alloc_node(rt_shape *parent, const rt_name *name)
{
    if (shape_total_count >= RT_SHAPE_MAX_TOTAL) return NULL;
    if (!shape_arena_cur || shape_arena_used >= RT_SHAPE_ARENA_CHUNK) {
        rt_shape *blk = (rt_shape *)calloc(RT_SHAPE_ARENA_CHUNK, sizeof(rt_shape));
        if (!blk) return NULL;
        shape_arena_cur = blk;
        shape_arena_used = 0u;
    }
    rt_shape *s = &shape_arena_cur[shape_arena_used++];
    s->id = 2u + shape_total_count;
    shape_total_count++;
    s->parent = parent;
    s->name = name;
    s->slot_idx = (int32_t)parent->nslots;
    s->nslots = parent->nslots + 1u;
    return s;
}

static void shape_build_idx(rt_shape *sh)
{
    uint16_t cap = 16u;
    while ((uint32_t)cap < sh->nslots * 2u) cap = (uint16_t)(cap << 1);
    rt_shape_idx_ent *tab = (rt_shape_idx_ent *)calloc((size_t)cap, sizeof(rt_shape_idx_ent));
    if (!tab) return;
    uint64_t mask = (uint64_t)cap - 1u;
    for (const rt_shape *p = sh; p && p->slot_idx >= 0; p = p->parent) {
        uint64_t i = ntab_hash(p->name) & mask;
        while (tab[i].name) i = (i + 1u) & mask;
        tab[i].name = p->name;
        tab[i].slot_idx = p->slot_idx;
    }
    sh->idx = tab;
    sh->idx_cap = cap;
    RT_ATOMIC_STORE_REL(&sh->idx_state, (unsigned char)0xFFu);
}

static inline int32_t rt_shape_find(rt_shape *sh, const rt_name *name)
{
    if (!sh || sh->nslots == 0u) return -1;
    unsigned char st = rt_mt_is_active()
        ? (unsigned char)RT_ATOMIC_LOAD_ACQ(&sh->idx_state)
        : (unsigned char)RT_ATOMIC_LOAD_RELAXED(&sh->idx_state);
    if (st == 0xFFu) {
        uint64_t mask = (uint64_t)sh->idx_cap - 1u;
        uint64_t i = ntab_hash(name) & mask;
        for (;;) {
            const rt_shape_idx_ent *e = &sh->idx[i];
            if (!e->name) return -1;
            if (e->name == name) return e->slot_idx;
            i = (i + 1u) & mask;
        }
    }
    if (sh->nslots > 8u) {
        bool built = false;
        if (rt_mt_is_active()) {
            rt_lock_acquire(&rt_shape_lock);
            unsigned char cur = (unsigned char)RT_ATOMIC_LOAD_RELAXED(&sh->idx_state);
            if (cur == 0xFFu) {
                built = true;
            } else {
                cur++;
                RT_ATOMIC_STORE_RELAXED(&sh->idx_state, cur);
                if (cur >= 4u) {
                    shape_build_idx(sh);
                    built = ((unsigned char)RT_ATOMIC_LOAD_RELAXED(&sh->idx_state) == 0xFFu);
                }
            }
            rt_lock_release(&rt_shape_lock);
        } else {
            unsigned char cur = (unsigned char)(st + 1u);
            RT_ATOMIC_STORE_RELAXED(&sh->idx_state, cur);
            if (cur >= 4u) {
                shape_build_idx(sh);
                built = ((unsigned char)RT_ATOMIC_LOAD_RELAXED(&sh->idx_state) == 0xFFu);
            }
        }
        if (built) {
            uint64_t mask = (uint64_t)sh->idx_cap - 1u;
            uint64_t i = ntab_hash(name) & mask;
            for (;;) {
                const rt_shape_idx_ent *e = &sh->idx[i];
                if (!e->name) return -1;
                if (e->name == name) return e->slot_idx;
                i = (i + 1u) & mask;
            }
        }
    }
    for (const rt_shape *p = sh; p && p->slot_idx >= 0; p = p->parent) {
        if (p->name == name) return p->slot_idx;
    }
    return -1;
}

static bool shape_edges_grow(rt_shape *sh)
{
    uint16_t ncap = sh->edge_cap ? (uint16_t)(sh->edge_cap << 1) : 4u;
    rt_shape_edge *nt = (rt_shape_edge *)calloc((size_t)ncap, sizeof(rt_shape_edge));
    if (!nt) return false;
    uint64_t mask = (uint64_t)ncap - 1u;
    for (uint16_t k = 0; k < sh->edge_cap; k++) {
        if (!sh->edges[k].name) continue;
        uint64_t j = ntab_hash(sh->edges[k].name) & mask;
        while (nt[j].name) j = (j + 1u) & mask;
        nt[j] = sh->edges[k];
    }
    free(sh->edges);
    sh->edges = nt;
    sh->edge_cap = ncap;
    return true;
}

static rt_shape *rt_shape_transition(rt_shape *from, const rt_name *name)
{
    if (!from) from = &rt_shape_root;
    if (from->is_dict_mode || from->nslots >= RT_SHAPE_MAX_SLOTS) return NULL;
    bool mt = rt_mt_is_active();
    if (mt) rt_lock_acquire(&rt_shape_lock);
    if (from->child0_name == name) {
        rt_shape *r = from->child0;
        if (mt) rt_lock_release(&rt_shape_lock);
        return r;
    }
    if (!from->child0) {
        rt_shape *child = shape_alloc_node(from, name);
        if (!child) { if (mt) rt_lock_release(&rt_shape_lock); return NULL; }
        from->child0_name = name;
        from->child0 = child;
        if (mt) rt_lock_release(&rt_shape_lock);
        return child;
    }
    if (from->edge_cap) {
        uint64_t mask = (uint64_t)from->edge_cap - 1u;
        uint64_t i = ntab_hash(name) & mask;
        for (;;) {
            if (!from->edges[i].name) break;
            if (from->edges[i].name == name) {
                rt_shape *r = from->edges[i].child;
                if (mt) rt_lock_release(&rt_shape_lock);
                return r;
            }
            i = (i + 1u) & mask;
        }
    }
    uint32_t max_br = (from == &rt_shape_root) ? RT_SHAPE_ROOT_MAX_BRANCH : RT_SHAPE_MAX_BRANCH;
    if ((uint32_t)from->edge_len >= max_br) { if (mt) rt_lock_release(&rt_shape_lock); return NULL; }
    if ((uint32_t)(from->edge_len + 1u) * 3u > (uint32_t)from->edge_cap * 2u) {
        if (!shape_edges_grow(from)) { if (mt) rt_lock_release(&rt_shape_lock); return NULL; }
    }
    rt_shape *child = shape_alloc_node(from, name);
    if (!child) { if (mt) rt_lock_release(&rt_shape_lock); return NULL; }
    uint64_t mask = (uint64_t)from->edge_cap - 1u;
    uint64_t i = ntab_hash(name) & mask;
    while (from->edges[i].name) i = (i + 1u) & mask;
    from->edges[i].name = name;
    from->edges[i].child = child;
    from->edge_len++;
    if (mt) rt_lock_release(&rt_shape_lock);
    return child;
}

static inline int64_t shape_bag_next_cap(int64_t need)
{
    if (need <= 2)  return 2;   /*  32 B (BiBOP class 2) */
    if (need <= 4)  return 4;   /*  48 B (BiBOP class 3) */
    if (need <= 6)  return 6;   /*  64 B (BiBOP class 4) */
    if (need <= 8)  return 8;   /*  80 B (BiBOP class 5) */
    if (need <= 12) return 12;  /* 112 B (BiBOP class 7) */
    if (need <= 18) return 18;  /* 160 B (BiBOP class 9) */
    if (need <= 26) return 26;  /* 224 B (BiBOP class 12) */
    if (need <= 38) return 38;  /* 320 B (BiBOP class 14) */
    if (need <= 54) return 54;  /* 448 B (BiBOP class 16) */
    return 64;                  /* 528 B -> 640 B (BiBOP class 18) */
}

static inline bool shape_bag_is_dict(const rt_shape_bag *bag)
{
    return bag->shape == &rt_shape_dict_mode;
}

static inline rt_dict *shape_bag_dict(const rt_shape_bag *bag)
{
    return rt_val_dict_ptr(bag->slots[0]);
}

static rt_shape_bag *shape_bag_new_dict(rt_dict *d)
{
    rt_shape_bag *bag = (rt_shape_bag *)rt_alloc_kind_uninit(sizeof(rt_shape_bag) + sizeof(rt_val), RT_GCK_TUPLE);
    bag->cap = 1;
    bag->shape = &rt_shape_dict_mode;
    bag->slots[0] = rt_val_dict(d);
    return bag;
}

static void shape_collect_names(const rt_shape *sh, const rt_name **out_names)
{
    for (const rt_shape *p = sh; p && p->slot_idx >= 0; p = p->parent) {
        out_names[p->slot_idx] = p->name;
    }
}

static rt_shape_bag *rt_shape_bag_grow_put(rt_obj *ob, rt_shape_bag *old_bag, rt_shape *next_sh, int32_t slot_idx, rt_val v)
{
    int64_t ncap = shape_bag_next_cap((int64_t)slot_idx + 1);
    size_t sz = sizeof(rt_shape_bag) + (size_t)ncap * sizeof(rt_val);
    rt_shape_bag *nb = (rt_shape_bag *)rt_alloc_kind_uninit(sz, RT_GCK_TUPLE);
    nb->cap = ncap;
    nb->shape = next_sh;
    int64_t old_n = old_bag ? (int64_t)old_bag->shape->nslots : 0;
    for (int64_t i = 0; i < old_n; i++) nb->slots[i] = old_bag->slots[i];
    nb->slots[slot_idx] = v;
    for (int64_t i = (int64_t)slot_idx + 1; i < ncap; i++) nb->slots[i].bits = 0;
    ob->extra = nb;
    rt_gc_wb(ob);
    return nb;
}

static rt_dict *shape_bag_to_dict(rt_obj *ob)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(ob);
    rt_shape_bag *bag = (rt_shape_bag *)ob->extra;
    if (bag && shape_bag_is_dict(bag)) {
        rt_dict *d = shape_bag_dict(bag);
        if (mt) rt_obj_unlock(ob);
        return d;
    }
    rt_dict *d = rt_dict_new();
    if (bag && bag->shape->nslots > 0u) {
        const rt_name *names[RT_SHAPE_MAX_SLOTS];
        uint32_t n = bag->shape->nslots;
        shape_collect_names(bag->shape, names);
        for (uint32_t i = 0; i < n; i++) {
            dict_set_name(d, names[i], bag->slots[i]);
        }
    }
    ob->extra = shape_bag_new_dict(d);
    rt_gc_wb(ob);
    if (mt) rt_obj_unlock(ob);
    return d;
}

rt_bool rt_obj_extra_get(const rt_obj *o, const rt_name *name, rt_val *out)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(o);
    const rt_shape_bag *bag = (const rt_shape_bag *)o->extra;
    if (!bag) { if (mt) rt_obj_unlock(o); return false; }
    if (shape_bag_is_dict(bag)) {
        rt_dict *d = shape_bag_dict(bag);
        if (mt) rt_obj_unlock(o);
        rt_val tmp;
        if (!dict_lookup_name(d, name, &tmp)) return false;
        if (out) *out = tmp;
        return true;
    }
    int32_t idx = rt_shape_find(bag->shape, name);
    if (idx < 0) { if (mt) rt_obj_unlock(o); return false; }
    if (out) *out = bag->slots[idx];
    if (mt) rt_obj_unlock(o);
    return true;
}

void rt_obj_extra_put(rt_obj *o, const rt_name *name, rt_val v)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(o);
    rt_shape_bag *bag = (rt_shape_bag *)o->extra;
    if (!bag) {
        if (!(o->cls->ready & RT_CLS_MODULE)) {
            rt_shape *next = rt_shape_transition(&rt_shape_root, name);
            if (next) {
                rt_shape_bag_grow_put(o, NULL, next, next->slot_idx, v);
                if (mt) rt_obj_unlock(o);
                return;
            }
        }
        rt_dict *d = rt_dict_new();
        dict_set_name(d, name, v);
        o->extra = shape_bag_new_dict(d);
        rt_gc_wb(o);
        if (mt) rt_obj_unlock(o);
        return;
    }
    if (shape_bag_is_dict(bag)) {
        rt_dict *d = shape_bag_dict(bag);
        if (mt) rt_obj_unlock(o);
        dict_set_name(d, name, v);
        return;
    }
    int32_t idx = rt_shape_find(bag->shape, name);
    if (idx >= 0) {
        bag->slots[idx] = v;
        rt_gc_wb_val(bag, v);
        if (mt) rt_obj_unlock(o);
        return;
    }
    rt_shape *next = rt_shape_transition(bag->shape, name);
    if (next) {
        int32_t nidx = next->slot_idx;
        if ((int64_t)nidx < bag->cap) {
            bag->slots[nidx] = v;
            bag->shape = next;
            rt_gc_wb_val(bag, v);
            if (mt) rt_obj_unlock(o);
            return;
        }
        rt_shape_bag_grow_put(o, bag, next, nidx, v);
        if (mt) rt_obj_unlock(o);
        return;
    }
    rt_dict *d = shape_bag_to_dict(o);
    if (mt) rt_obj_unlock(o);
    dict_set_name(d, name, v);
}

static bool rt_obj_extra_del(rt_obj *o, const rt_name *name)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(o);
    rt_shape_bag *bag = (rt_shape_bag *)o->extra;
    if (!bag) { if (mt) rt_obj_unlock(o); return false; }
    if (shape_bag_is_dict(bag)) {
        rt_dict *d = shape_bag_dict(bag);
        if (mt) rt_obj_unlock(o);
        return dict_delete_name(d, name);
    }
    if (rt_shape_find(bag->shape, name) < 0) { if (mt) rt_obj_unlock(o); return false; }
    rt_dict *d = shape_bag_to_dict(o);
    if (mt) rt_obj_unlock(o);
    return dict_delete_name(d, name);
}

static void rt_obj_extra_copy(rt_obj *dst, const rt_obj *src)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(src);
    const rt_shape_bag *sbag = (const rt_shape_bag *)src->extra;
    if (!sbag) { if (mt) rt_obj_unlock(src); return; }
    if (shape_bag_is_dict(sbag)) {
        rt_dict *sd = shape_bag_dict(sbag);
        if (mt) rt_obj_unlock(src);
        if (mt) rt_obj_lock(sd);
        int64_t n = sd->nent;
        rt_val *ks = n > 0 ? rt_alloc_kind((size_t)n * sizeof(rt_val), RT_GCK_VALS) : NULL;
        rt_val *vs = n > 0 ? rt_alloc_kind((size_t)n * sizeof(rt_val), RT_GCK_VALS) : NULL;
        int64_t m = 0;
        for (int64_t i = 0; i < n; i++) {
            rt_val k = sd->ent[i].key;
            if (rt_val_is_str(k)) { ks[m] = k; vs[m] = sd->ent[i].value; m++; }
        }
        if (mt) rt_obj_unlock(sd);
        for (int64_t i = 0; i < m; i++) {
            rt_obj_extra_put(dst, rt_name_intern(*rt_val_str_ptr(ks[i])), vs[i]);
        }
        return;
    }
    int64_t cap = sbag->cap;
    size_t sz = sizeof(rt_shape_bag) + (size_t)cap * sizeof(rt_val);
    rt_shape_bag *dbag = (rt_shape_bag *)rt_alloc_kind_uninit(sz, RT_GCK_TUPLE);
    dbag->cap = cap;
    dbag->shape = sbag->shape;
    for (int64_t i = 0; i < cap; i++) dbag->slots[i] = sbag->slots[i];
    if (mt) rt_obj_unlock(src);
    if (mt) rt_obj_lock(dst);
    dst->extra = dbag;
    rt_gc_wb(dst);
    if (mt) rt_obj_unlock(dst);
}

rt_str rt_obj_extra_ns_repr(const rt_obj *o)
{
    rt_str out = rt_str_concat((rt_str){ o->cls->name, (int64_t)strlen(o->cls->name) }, RT_STR("("));
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(o);
    const rt_shape_bag *bag = (const rt_shape_bag *)o->extra;
    bool first = true;
    if (bag) {
        if (shape_bag_is_dict(bag)) {
            rt_dict *d = shape_bag_dict(bag);
            if (mt) rt_obj_unlock(o);
            if (mt) {
                rt_obj_lock(d);
                int64_t n = d->nent;
                rt_val *ks = n > 0 ? rt_alloc_kind((size_t)n * sizeof(rt_val), RT_GCK_VALS) : NULL;
                rt_val *vs = n > 0 ? rt_alloc_kind((size_t)n * sizeof(rt_val), RT_GCK_VALS) : NULL;
                int64_t m = 0;
                for (int64_t i = 0; i < n; i++) {
                    rt_val k = d->ent[i].key;
                    if (rt_val_is_str(k)) { ks[m] = k; vs[m] = d->ent[i].value; m++; }
                }
                rt_obj_unlock(d);
                for (int64_t i = 0; i < m; i++) {
                    if (!first) out = rt_str_concat(out, RT_STR(", "));
                    first = false;
                    out = rt_str_concat(out, *rt_val_str_ptr(ks[i]));
                    out = rt_str_concat(out, RT_STR("="));
                    out = rt_str_concat(out, rt_val_repr(vs[i]));
                }
            } else {
                for (int64_t i = 0; i < d->nent; i++) {
                    rt_val k = d->ent[i].key;
                    if (!rt_val_is_str(k)) continue;
                    if (!first) out = rt_str_concat(out, RT_STR(", "));
                    first = false;
                    out = rt_str_concat(out, *rt_val_str_ptr(k));
                    out = rt_str_concat(out, RT_STR("="));
                    out = rt_str_concat(out, rt_val_repr(d->ent[i].value));
                }
            }
        } else if (bag->shape->nslots > 0u) {
            const rt_name *names[RT_SHAPE_MAX_SLOTS];
            rt_val vals[RT_SHAPE_MAX_SLOTS];
            uint32_t n = bag->shape->nslots;
            shape_collect_names(bag->shape, names);
            for (uint32_t i = 0; i < n; i++) vals[i] = bag->slots[i];
            if (mt) rt_obj_unlock(o);
            for (uint32_t i = 0; i < n; i++) {
                if (!first) out = rt_str_concat(out, RT_STR(", "));
                first = false;
                out = rt_str_concat(out, names[i]->s);
                out = rt_str_concat(out, RT_STR("="));
                out = rt_str_concat(out, rt_val_repr(vals[i]));
            }
        } else {
            if (mt) rt_obj_unlock(o);
        }
    } else {
        if (mt) rt_obj_unlock(o);
    }
    return rt_str_concat(out, RT_STR(")"));
}
