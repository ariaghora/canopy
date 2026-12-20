/* canopy runtime, part 4c: set and frozenset. Included by rt.c after rt_val.inc.
 *
 * A replica of CPython's Objects/setobject.c: the same hash functions (int, float, bool, None, str, tuple, frozenset), the same open
 * addressing table (LINEAR_PROBES 9, perturb shift 5, dummy entries, fill / used / mask), the same resize policy and the same way
 * union, intersection, difference, symmetric_difference, copy, update, pop (the finger) and discard work, so that the iteration order
 * of every set, and therefore repr, list(s), for loops and pop(), is the order python3 prints.
 *
 * Strings: CPython randomises str hashes per process. Here str uses siphash13 with the zero key over the PEP 393 canonical buffer
 * (1, 2 or 4 bytes per code point, little endian), which is exactly what python3 computes under PYTHONHASHSEED=0. A set of strs
 * therefore matches python3 only when python3 runs with PYTHONHASHSEED=0 (the test harness does). Two things cannot match: the hash
 * of a NaN (CPython hashes the object's address) and the hash of an instance, class or function (also its address). */

#define SET_MINSIZE 8
#define SET_LINEAR_PROBES 9
#define SET_PERTURB_SHIFT 5
#define SET_MAX_TABLE ((int64_t)1 << 25)

static uint64_t set_shuffle_bits(uint64_t h) { return ((h ^ 89869747ULL) ^ (h << 16)) * 3644798167ULL; }

static int64_t rt_set_frozen_hash(rt_set *so)
{
    if (so->hash != -1) return so->hash;
    uint64_t hash = 0;
    for (int64_t i = 0; i <= so->mask; i++) hash ^= set_shuffle_bits((uint64_t)so->table[i].hash);
    if ((so->mask + 1 - so->fill) & 1) hash ^= set_shuffle_bits(0);
    if ((so->fill - so->used) & 1) hash ^= set_shuffle_bits((uint64_t)-1);
    hash ^= ((uint64_t)so->used + 1) * 1927868237ULL;
    hash ^= (hash >> 11) ^ (hash >> 25);
    hash = hash * 69069ULL + 907133923ULL;
    if (hash == (uint64_t)-1) hash = 590923713ULL;
    so->hash = (int64_t)hash;
    return so->hash;
}

static int64_t set_key_hash(rt_val key)                              /* the hash of an element: TypeError: cannot use 'list' as a set element (...) */
{
    const char *bad = NULL;
    int64_t h = py_hash(key, &bad);
    if (bad) rt_fail_fmt("TypeError", "cannot use '%s' as a set element (unhashable type: '%s')", tag_name(key), bad);
    return h;
}

static int64_t plain_key_hash(rt_val key)                            /* the same, with the plain message of hash(): intersection, issubset */
{
    const char *bad = NULL;
    int64_t h = py_hash(key, &bad);
    if (bad) rt_fail_fmt("TypeError", "unhashable type: '%s'", bad);
    return h;
}

/* ---------- the table ---------- */

static rt_set_entry *set_alloc_table(int64_t n)
{
    rt_set_entry *t = rt_alloc_kind((size_t)n * sizeof *t, RT_GCK_SET_ENT);
    for (int64_t i = 0; i < n; i++) { t[i].key = rt_val_set_null(); t[i].hash = 0; }
    return t;
}

static rt_bool rt_set_eq(const rt_set *a, const rt_set *b);
static rt_bool rt_set_order(rt_set *a, rt_set *b, int op);
static rt_val rt_set_binop(int op, rt_val a, rt_val b);

static const rt_set_ops_t set_ops_table = {
    .frozen_hash = rt_set_frozen_hash,
    .iter = rt_set_iter,
    .iter_next = rt_set_iter_next,
    .eq = rt_set_eq,
    .order = rt_set_order,
    .binop = rt_set_binop,
    .has = rt_set_has,
    .call_method = rt_set_call_method,
};

static rt_set *set_new(int frozen)
{
    if (!rt_set_ops) rt_set_ops = &set_ops_table;
    rt_set *s = rt_alloc_kind(sizeof *s, RT_GCK_SET);
    s->fill = 0; s->used = 0; s->mask = SET_MINSIZE - 1;
    s->table = set_alloc_table(SET_MINSIZE);
    s->hash = -1; s->finger = 0; s->frozen = frozen;
    rt_gc_wb_small(s);
    return s;
}

static void set_empty_to_minsize(rt_set *so)
{
    so->fill = 0; so->used = 0; so->mask = SET_MINSIZE - 1;
    so->table = set_alloc_table(SET_MINSIZE);
    so->hash = -1;
    rt_gc_wb_small(so);
}

static void set_insert_clean(rt_set_entry *table, uint64_t mask, rt_val key, int64_t hash)
{
    uint64_t perturb = (uint64_t)hash, i = (uint64_t)hash & mask;
    rt_set_entry *entry;
    for (;;) {
        entry = &table[i];
        if (rt_val_is_set_null(entry->key)) break;
        if (i + SET_LINEAR_PROBES <= mask) {
            int j, found = 0;
            for (j = 0; j < SET_LINEAR_PROBES; j++) {
                entry++;
                if (rt_val_is_set_null(entry->key)) { found = 1; break; }
            }
            if (found) break;
        }
        perturb >>= SET_PERTURB_SHIFT;
        i = (i * 5 + 1 + perturb) & mask;
    }
    entry->key = key;
    entry->hash = hash;
    rt_gc_wb_buf_val(table, (size_t)(mask + 1) * sizeof(rt_set_entry), entry, key);
}

static inline void set_insert_clean_young(rt_set_entry *table, uint64_t mask, rt_val key, int64_t hash)
{
    uint64_t i = (uint64_t)hash & mask, perturb = (uint64_t)hash;
    rt_set_entry *entry;
    for (;;) {
        entry = &table[i];
        if (rt_val_is_set_null(entry->key)) break;
        if (i + SET_LINEAR_PROBES <= mask) {
            int j, found = 0;
            for (j = 0; j < SET_LINEAR_PROBES; j++) {
                entry++;
                if (rt_val_is_set_null(entry->key)) { found = 1; break; }
            }
            if (found) break;
        }
        perturb >>= SET_PERTURB_SHIFT;
        i = (i * 5 + 1 + perturb) & mask;
    }
    entry->key = key;
    entry->hash = hash;
}

static void set_table_resize(rt_set *so, int64_t minused)
{
    int64_t oldmask = so->mask;
    rt_set_entry *oldtable = so->table;
    rt_set_entry small_copy[SET_MINSIZE];
    int64_t newsize = SET_MINSIZE;
    while (newsize <= minused) {
        newsize <<= 1;
        if (newsize > SET_MAX_TABLE) rt_fail("MemoryError", "");
    }
    rt_set_entry *newtable;
    bool in_place = false;
    if (newsize == SET_MINSIZE && oldmask == SET_MINSIZE - 1) {
        if (so->fill == so->used) return;                  /* a small table without dummies: nothing to do */
        memcpy(small_copy, oldtable, sizeof small_copy);    /* rebuild the small table in place to purge the dummies */
        oldtable = small_copy;
        newtable = so->table;
        in_place = true;
        for (int64_t i = 0; i < SET_MINSIZE; i++) { newtable[i].key = rt_val_set_null(); newtable[i].hash = 0; }
    } else {
        newtable = set_alloc_table(newsize);
    }
    so->mask = newsize - 1;
    so->table = newtable;
    rt_gc_wb_small(so);
    uint64_t newmask = (uint64_t)so->mask;
    if (so->fill == so->used) {
        for (int64_t i = 0; i <= oldmask; i++)
            if (!rt_val_is_set_null(oldtable[i].key)) {
                if (in_place) set_insert_clean(newtable, newmask, oldtable[i].key, oldtable[i].hash);
                else set_insert_clean_young(newtable, newmask, oldtable[i].key, oldtable[i].hash);
            }
    } else {
        so->fill = so->used;
        for (int64_t i = 0; i <= oldmask; i++)
            if (!rt_val_is_set_null(oldtable[i].key) && !rt_val_is_dummy(oldtable[i].key))
                {
                    if (in_place) set_insert_clean(newtable, newmask, oldtable[i].key, oldtable[i].hash);
                    else set_insert_clean_young(newtable, newmask, oldtable[i].key, oldtable[i].hash);
                }
    }
}

static void set_add_entry(rt_set *so, rt_val key, int64_t hash)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(so);
    uint64_t mask = (uint64_t)so->mask, i = (uint64_t)hash & mask, perturb = (uint64_t)hash;
    rt_set_entry *freeslot = NULL, *entry;
    for (;;) {
        entry = &so->table[i];
        int probes = (i + SET_LINEAR_PROBES <= mask) ? SET_LINEAR_PROBES : 0;
        do {
            if (rt_val_is_set_null(entry->key)) goto found_unused_or_dummy;
            if (entry->hash == hash) {
                if (rt_key_eq(entry->key, key)) { if (mt) rt_obj_unlock(so); return; }    /* already there */
            } else if (rt_val_is_dummy(entry->key)) {
                freeslot = entry;      /* python3 3.15 reuses the LAST dummy it passed (a simulation of both rules, 3000 random sequences: only this one agrees) */
            }
            entry++;
        } while (probes--);
        perturb >>= SET_PERTURB_SHIFT;
        i = (i * 5 + 1 + perturb) & mask;
    }
found_unused_or_dummy:
    if (freeslot) {
        so->used++;
        freeslot->key = key;
        freeslot->hash = hash;
        rt_gc_wb_buf_val(so->table, (size_t)(mask + 1) * sizeof(rt_set_entry), freeslot, key);
        if (mt) rt_obj_unlock(so);
        return;
    }
    so->fill++;
    so->used++;
    entry->key = key;
    entry->hash = hash;
    rt_gc_wb_buf_val(so->table, (size_t)(mask + 1) * sizeof(rt_set_entry), entry, key);
    if ((uint64_t)so->fill * 5 < mask * 3) { if (mt) rt_obj_unlock(so); return; }
    set_table_resize(so, so->used > 50000 ? so->used * 2 : so->used * 4);
    if (mt) rt_obj_unlock(so);
}

static rt_set_entry *set_lookkey(const rt_set *so, rt_val key, int64_t hash)   /* the matching entry, or the unused slot that ends the search */
{
    uint64_t mask = (uint64_t)so->mask, i = (uint64_t)hash & mask, perturb = (uint64_t)hash;
    for (;;) {
        rt_set_entry *entry = &so->table[i];
        int probes = (i + SET_LINEAR_PROBES <= mask) ? SET_LINEAR_PROBES : 0;
        do {
            if (rt_val_is_set_null(entry->key)) return entry;
            if (entry->hash == hash && rt_key_eq(entry->key, key)) return entry;
            entry++;
        } while (probes--);
        perturb >>= SET_PERTURB_SHIFT;
        i = (i * 5 + 1 + perturb) & mask;
    }
}

static bool set_contains_entry(const rt_set *so, rt_val key, int64_t hash)
{
    return !rt_val_is_set_null(set_lookkey(so, key, hash)->key);
}

static bool set_discard_entry(rt_set *so, rt_val key, int64_t hash)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(so);
    rt_set_entry *entry = set_lookkey(so, key, hash);
    if (rt_val_is_set_null(entry->key)) { if (mt) rt_obj_unlock(so); return false; }
    entry->key = rt_val_dummy();
    entry->hash = -1;
    so->used--;
    if (mt) rt_obj_unlock(so);
    return true;
}

static bool set_next(const rt_set *so, int64_t *pos, const rt_set_entry **ep)
{
    int64_t i = *pos;
    while (i <= so->mask && (rt_val_is_set_null(so->table[i].key) || rt_val_is_dummy(so->table[i].key))) i++;
    *pos = i + 1;
    if (i > so->mask) return false;
    *ep = &so->table[i];
    return true;
}

/* a set used as an element of a lookup is looked up as the frozenset with the same elements */
static rt_set *set_frozen_copy(rt_set *so);

static rt_val set_lookup_key(rt_val key)
{
    if (rt_val_is_set(key) && !rt_val_set_ptr(key)->frozen) return rt_val_set(set_frozen_copy(rt_val_set_ptr(key)));
    return key;
}

void rt_set_add(rt_set *so, rt_val key) { set_add_entry(so, key, set_key_hash(key)); }

rt_bool rt_set_has(rt_set *so, rt_val key)
{
    key = set_lookup_key(key);
    int64_t h = set_key_hash(key);
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(so);
    rt_bool r = set_contains_entry(so, key, h);
    if (mt) rt_obj_unlock(so);
    return r;
}

/* ---------- bulk operations ---------- */

static void set_merge(rt_set *so, const rt_set *other)
{
    if (other == so || other->used == 0) return;
    if ((uint64_t)(so->fill + other->used) * 5 >= (uint64_t)so->mask * 3) set_table_resize(so, (so->used + other->used) * 2);
    if (so->fill == 0 && so->mask == other->mask && other->fill == other->used) {
        for (int64_t i = 0; i <= other->mask; i++) {
            if (!rt_val_is_set_null(other->table[i].key)) {
                so->table[i].key = other->table[i].key;
                so->table[i].hash = other->table[i].hash;
                rt_gc_wb_buf_val(so->table, (size_t)(so->mask + 1) * sizeof(rt_set_entry), &so->table[i], other->table[i].key);
            }
        }
        so->fill = other->fill;
        so->used = other->used;
        return;
    }
    if (so->fill == 0) {
        so->fill = other->used;
        so->used = other->used;
        for (int64_t i = 0; i <= other->mask; i++) {
            const rt_set_entry *e = &other->table[i];
            if (!rt_val_is_set_null(e->key) && !rt_val_is_dummy(e->key)) set_insert_clean(so->table, (uint64_t)so->mask, e->key, e->hash);
        }
        return;
    }
    for (int64_t i = 0; i <= other->mask; i++) {
        const rt_set_entry *e = &other->table[i];
        if (!rt_val_is_set_null(e->key) && !rt_val_is_dummy(e->key)) set_add_entry(so, e->key, e->hash);
    }
}

static void set_update_internal(rt_set *so, rt_val other)
{
    if (rt_val_is_set(other)) { set_merge(so, rt_val_set_ptr(other)); return; }
    if (rt_val_is_dict(other)) {
        rt_dict *d = rt_val_dict_ptr(other);
        if ((uint64_t)(so->fill + d->len) * 5 >= (uint64_t)so->mask * 3) set_table_resize(so, (so->used + d->len) * 2);
        for (int64_t i = 0; i < d->nent; i++) {
            if (rt_val_is_dummy(d->ent[i].key)) continue;
            rt_val k = d->ent[i].key;
            set_add_entry(so, k, set_key_hash(k));
        }
        return;
    }
    rt_iter it = rt_val_iter(other);
    rt_val k;
    while (rt_iter_next(&it, &k)) set_add_entry(so, k, set_key_hash(k));
}

void rt_set_update(rt_set *so, rt_val other) { set_update_internal(so, other); }

static rt_set *set_make(int frozen, rt_val iterable)
{
    rt_set *so = set_new(frozen);
    set_update_internal(so, iterable);
    return so;
}

static rt_set *set_copy(const rt_set *so)
{
    rt_set *r = set_new(so->frozen);
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(so);
    set_merge(r, so);
    if (mt) rt_obj_unlock(so);
    return r;
}

static rt_set *set_frozen_copy(rt_set *so)
{
    rt_set *r = set_new(1);
    set_merge(r, so);
    return r;
}

static void set_swap_bodies(rt_set *a, rt_set *b)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(a);
    int64_t t;
    rt_set_entry *u;
    t = a->fill; a->fill = b->fill; b->fill = t;
    t = a->used; a->used = b->used; b->used = t;
    t = a->mask; a->mask = b->mask; b->mask = t;
    u = a->table; a->table = b->table; b->table = u;
    rt_gc_wb_small(a);
    rt_gc_wb_small(b);
    a->hash = -1;
    b->hash = -1;
    if (mt) rt_obj_unlock(a);
}

static void set_clear_internal(rt_set *so)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(so);
    set_empty_to_minsize(so);
    if (mt) rt_obj_unlock(so);
}

static rt_set *set_intersection(rt_set *so, rt_val other)
{
    if (rt_val_is_set(other) && rt_val_set_ptr(other) == so) return set_copy(so);
    rt_set *result = set_new(so->frozen);
    if (rt_val_is_set(other)) {
        rt_set *look = so, *iter = rt_val_set_ptr(other);
        if (iter->used > look->used) { rt_set *tmp = look; look = iter; iter = tmp; }
        int64_t pos = 0;
        const rt_set_entry *e;
        while (set_next(iter, &pos, &e)) {
            if (set_contains_entry(look, e->key, e->hash)) set_add_entry(result, e->key, e->hash);
        }
        return result;
    }
    rt_iter it = rt_val_iter(other);
    rt_val k;
    while (rt_iter_next(&it, &k)) {
        int64_t h = plain_key_hash(k);
        if (set_contains_entry(so, k, h)) set_add_entry(result, k, h);
    }
    return result;
}

static void set_difference_update_internal(rt_set *so, rt_val other)
{
    if (rt_val_is_set(other) && rt_val_set_ptr(other) == so) { set_clear_internal(so); return; }
    if (rt_val_is_set(other)) {
        rt_set *oth = rt_val_set_ptr(other);
        if ((oth->used >> 3) > so->used) oth = set_intersection(so, other);
        int64_t pos = 0;
        const rt_set_entry *e;
        while (set_next(oth, &pos, &e)) set_discard_entry(so, e->key, e->hash);
    } else {
        rt_iter it = rt_val_iter(other);
        rt_val k;
        while (rt_iter_next(&it, &k)) set_discard_entry(so, k, set_key_hash(k));
    }
    if ((uint64_t)(so->fill - so->used) <= (uint64_t)so->mask / 4) return;
    set_table_resize(so, so->used > 50000 ? so->used * 2 : so->used * 4);
}

static rt_set *set_copy_and_difference(rt_set *so, rt_val other)
{
    rt_set *r = set_copy(so);
    set_difference_update_internal(r, other);
    return r;
}

static rt_set *set_difference(rt_set *so, rt_val other)
{
    int64_t other_size;
    if (rt_val_is_set(other)) other_size = rt_val_set_ptr(other)->used;
    else if (rt_val_is_dict(other)) other_size = rt_val_dict_ptr(other)->len;
    else return set_copy_and_difference(so, other);
    if ((so->used >> 2) > other_size) return set_copy_and_difference(so, other);
    rt_set *result = set_new(so->frozen);
    int64_t pos = 0;
    const rt_set_entry *e;
    while (set_next(so, &pos, &e)) {
        bool in_other = rt_val_is_dict(other) ? (dict_find(rt_val_dict_ptr(other), e->key, mix64((uint64_t)e->hash), NULL) >= 0) : set_contains_entry(rt_val_set_ptr(other), e->key, e->hash);
        if (!in_other) set_add_entry(result, e->key, e->hash);
    }
    return result;
}

/* so ^= other, where `other` is a set, an exact dict or any iterable */
static void set_symdiff_update(rt_set *so, rt_val other)
{
    if (rt_val_is_set(other) && rt_val_set_ptr(other) == so) { set_clear_internal(so); return; }
    if (rt_val_is_dict(other)) {
        rt_dict *d = rt_val_dict_ptr(other);
        for (int64_t i = 0; i < d->nent; i++) {
            if (rt_val_is_dummy(d->ent[i].key)) continue;
            rt_val k = d->ent[i].key;
            int64_t h = set_key_hash(k);
            if (!set_discard_entry(so, k, h)) set_add_entry(so, k, h);
        }
        return;
    }
    rt_set *oth = rt_val_is_set(other) ? rt_val_set_ptr(other) : set_make(so->frozen, other);
    int64_t pos = 0;
    const rt_set_entry *e;
    while (set_next(oth, &pos, &e)) {
        if (!set_discard_entry(so, e->key, e->hash)) set_add_entry(so, e->key, e->hash);
    }
}

static rt_set *set_symmetric_difference(rt_set *so, rt_val other)
{
    rt_set *result = set_make(so->frozen, other);
    set_symdiff_update(result, rt_val_set(so));
    return result;
}

static bool set_issubset_set(rt_set *so, rt_set *other)
{
    if (so->used > other->used) return false;
    int64_t pos = 0;
    const rt_set_entry *e;
    while (set_next(so, &pos, &e)) if (!set_contains_entry(other, e->key, e->hash)) return false;
    return true;
}

static bool set_issubset(rt_set *so, rt_val other)
{
    if (rt_val_is_set(other)) return set_issubset_set(so, rt_val_set_ptr(other));
    rt_set *tmp = set_new(0);                                  /* plain hash errors, like CPython's issubset */
    rt_iter it = rt_val_iter(other);
    rt_val k;
    while (rt_iter_next(&it, &k)) set_add_entry(tmp, k, plain_key_hash(k));
    return set_issubset_set(so, tmp);
}

static bool set_issuperset(rt_set *so, rt_val other)
{
    if (rt_val_is_set(other)) return set_issubset_set(rt_val_set_ptr(other), so);
    rt_iter it = rt_val_iter(other);
    rt_val k;
    while (rt_iter_next(&it, &k)) {
        if (!set_contains_entry(so, k, set_key_hash(k))) return false;
    }
    return true;
}

static bool set_isdisjoint(rt_set *so, rt_val other)
{
    if (rt_val_is_set(other)) {
        rt_set *look = so, *iter = rt_val_set_ptr(other);
        if (iter == look) return look->used == 0;
        if (iter->used > look->used) { rt_set *tmp = look; look = iter; iter = tmp; }
        int64_t pos = 0;
        const rt_set_entry *e;
        while (set_next(iter, &pos, &e)) if (set_contains_entry(look, e->key, e->hash)) return false;
        return true;
    }
    rt_iter it = rt_val_iter(other);
    rt_val k;
    while (rt_iter_next(&it, &k)) {
        if (set_contains_entry(so, k, set_key_hash(k))) return false;
    }
    return true;
}

/* ---------- constructors ---------- */

rt_val rt_set_empty(int frozen) { return rt_val_set(set_new(frozen)); }

rt_val rt_set_from(rt_val iterable, int frozen)
{
    if (frozen && rt_val_is_set(iterable) && rt_val_set_ptr(iterable)->frozen) return iterable;
    return rt_val_set(set_make(frozen, iterable));
}

rt_val rt_set_display(int64_t n, const rt_val *items)
{
    rt_set *so = set_new(0);
    for (int64_t i = 0; i < n; i++) rt_set_add(so, items[i]);
    return rt_val_set(so);
}

rt_val rt_set_display_const(int64_t n, const rt_val *items)
{
    rt_set *frozen = set_new(1);                                /* the frozenset constant of the code object: filled one by one */
    for (int64_t i = 0; i < n; i++) rt_set_add(frozen, items[i]);
    rt_set *so = set_new(0);                                    /* BUILD_SET 0, then SET_UPDATE with the constant */
    set_merge(so, frozen);
    return rt_val_set(so);
}

/* ---------- comparison, operators ---------- */

static rt_bool rt_set_eq(const rt_set *a, const rt_set *b)
{
    if (a == b) return true;
    if (a->used != b->used) return false;
    return set_issubset_set((rt_set *)a, (rt_set *)b);
}

static rt_bool rt_set_order(rt_set *a, rt_set *b, int op)
{
    switch (op) {
    case 0: return a->used < b->used && set_issubset_set(a, b);
    case 1: return set_issubset_set(a, b);
    case 2: return a->used > b->used && set_issubset_set(b, a);
    default: return set_issubset_set(b, a);
    }
}

static rt_val rt_set_binop(int op, rt_val a, rt_val b)
{
    rt_set *x = rt_val_set_ptr(a);
    switch (op) {
    case '|': {
        rt_set *r = set_copy(x);
        if (x != rt_val_set_ptr(b)) set_merge(r, rt_val_set_ptr(b));
        return rt_val_set(r);
    }
    case '&': return rt_val_set(set_intersection(x, b));
    case '-': return rt_val_set(set_difference(x, b));
    default: return rt_val_set(set_symmetric_difference(x, b));
    }
}

static _Noreturn void set_inplace_unsupported(const char *op, rt_val a, rt_val b)
{
    rt_fail_fmt("TypeError", "unsupported operand type(s) for %s: '%s' and '%s'", op, tag_name(a), tag_name(b));
}

rt_val rt_val_ior(rt_val a, rt_val b)
{
    if (rt_val_is_dict(a) && !rt_val_dict_ptr(a)->proxy) return rt_val_dict_ior(a, b);   /* dict |= x is dict.update(x) in place: a non-iterable says "not iterable" */
    if (rt_val_is_set(a) && !rt_val_is_set(b) && !view_setlike(b)) set_inplace_unsupported("|=", a, b);
    if (rt_val_is_set(a) && rt_val_is_set(b) && !rt_val_set_ptr(a)->frozen) { set_merge(rt_val_set_ptr(a), rt_val_set_ptr(b)); return a; }
    return rt_val_or(a, b);
}

rt_val rt_val_iand(rt_val a, rt_val b)
{
    if (rt_val_is_set(a) && !rt_val_is_set(b) && !view_setlike(b)) set_inplace_unsupported("&=", a, b);
    if (rt_val_is_set(a) && rt_val_is_set(b) && !rt_val_set_ptr(a)->frozen) {
        rt_set *tmp = set_intersection(rt_val_set_ptr(a), b);
        set_swap_bodies(rt_val_set_ptr(a), tmp);
        return a;
    }
    return rt_val_and(a, b);
}

rt_val rt_val_isub(rt_val a, rt_val b)
{
    if (rt_val_is_set(a) && !rt_val_is_set(b) && !view_setlike(b)) set_inplace_unsupported("-=", a, b);
    if (rt_val_is_set(a) && rt_val_is_set(b) && !rt_val_set_ptr(a)->frozen) { set_difference_update_internal(rt_val_set_ptr(a), b); return a; }
    return rt_val_sub(a, b);
}

rt_val rt_val_ixor(rt_val a, rt_val b)
{
    if (rt_val_is_set(a) && !rt_val_is_set(b) && !view_setlike(b)) set_inplace_unsupported("^=", a, b);
    if (rt_val_is_set(a) && rt_val_is_set(b) && !rt_val_set_ptr(a)->frozen) { set_symdiff_update(rt_val_set_ptr(a), b); return a; }
    return rt_val_xor(a, b);
}

/* ---------- iteration ---------- */

rt_iter rt_set_iter(rt_set *s)
{
    rt_iter it = iter_blank(RT_IT_SET);
    it.u.st = s;
    it.used = s->used;
    return it;
}

rt_bool rt_set_iter_next(rt_iter *it, rt_val *out)
{
    rt_set *so = it->u.st;
    if (it->used != so->used) {
        it->used = -1;
        rt_fail("RuntimeError", "Set changed size during iteration");
    }
    int64_t i = it->pos;
    while (i <= so->mask && (rt_val_is_set_null(so->table[i].key) || rt_val_is_dummy(so->table[i].key))) i++;
    it->pos = i + 1;
    if (i > so->mask) { it->kind = RT_IT_DONE; return false; }
    *out = so->table[i].key;
    return true;
}

/* ---------- methods ---------- */

static void set_argc(const rt_set *so, const char *name, int64_t n, int exactly_one)
{
    const char *tn = so->frozen ? "frozenset" : "set";
    if (!exactly_one && n != 0) rt_fail_fmt("TypeError", "%s.%s() takes no arguments (%lld given)", tn, name, (long long)n);
    if (exactly_one && n != 1) rt_fail_fmt("TypeError", "%s.%s() takes exactly one argument (%lld given)", tn, name, (long long)n);
}

static rt_val set_bool(bool b) { return rt_val_bool(b); }

rt_val rt_set_call_method(rt_val recv, const char *name, rt_val *args, int64_t nargs)
{
    rt_set *so = rt_val_set_ptr(recv);
#define M(s) (strcmp(name, (s)) == 0)
    switch (name[0]) {
    case '_':
        if (M("__contains__")) { set_argc(so, name, nargs, 1); return set_bool(rt_set_has(so, args[0])); }
        if (M("__len__")) { set_argc(so, name, nargs, 0); return rt_val_int(so->used); }
        break;
    case 'a':
        if (!so->frozen && M("add")) { set_argc(so, name, nargs, 1); rt_set_add(so, args[0]); return rt_val_none(); }
        break;
    case 'c':
        if (M("copy")) { set_argc(so, name, nargs, 0); return so->frozen ? recv : rt_val_set(set_copy(so)); }
        if (!so->frozen && M("clear")) { set_argc(so, name, nargs, 0); set_clear_internal(so); return rt_val_none(); }
        break;
    case 'd':
        if (M("difference")) {
            if (nargs == 0) return rt_val_set(set_copy(so));
            rt_set *r = set_difference(so, args[0]);
            for (int64_t i = 1; i < nargs; i++) set_difference_update_internal(r, args[i]);
            return rt_val_set(r);
        }
        if (!so->frozen && M("discard")) {
            set_argc(so, name, nargs, 1);
            rt_val key = set_lookup_key(args[0]);
            (void)set_discard_entry(so, key, set_key_hash(key));
            return rt_val_none();
        }
        if (!so->frozen && M("difference_update")) {
            for (int64_t i = 0; i < nargs; i++) set_difference_update_internal(so, args[i]);
            return rt_val_none();
        }
        break;
    case 'i':
        if (M("intersection")) {
            if (nargs == 0) return rt_val_set(set_copy(so));
            rt_set *r = so;
            for (int64_t i = 0; i < nargs; i++) r = set_intersection(r, args[i]);
            return rt_val_set(r);
        }
        if (M("issubset")) { set_argc(so, name, nargs, 1); return set_bool(set_issubset(so, args[0])); }
        if (M("issuperset")) { set_argc(so, name, nargs, 1); return set_bool(set_issuperset(so, args[0])); }
        if (M("isdisjoint")) { set_argc(so, name, nargs, 1); return set_bool(set_isdisjoint(so, args[0])); }
        if (!so->frozen && M("intersection_update")) {
            if (nargs == 0) return rt_val_none();
            rt_set *r = so;
            for (int64_t i = 0; i < nargs; i++) r = set_intersection(r, args[i]);
            if (r != so) set_swap_bodies(so, r);
            return rt_val_none();
        }
        break;
    case 'p':
        if (!so->frozen && M("pop")) {
            set_argc(so, name, nargs, 0);
            bool mt = rt_mt_is_active();
            if (mt) rt_obj_lock(so);
            if (so->used == 0) rt_fail_key(rt_val_str(RT_STR("pop from an empty set")));
            rt_set_entry *entry = so->table + (so->finger & so->mask);
            rt_set_entry *limit = so->table + so->mask;
            while (rt_val_is_set_null(entry->key) || rt_val_is_dummy(entry->key)) {
                entry++;
                if (entry > limit) entry = so->table;
            }
            rt_val key = entry->key;
            entry->key = rt_val_dummy();
            entry->hash = -1;
            so->used--;
            so->finger = entry - so->table + 1;
            if (mt) rt_obj_unlock(so);
            return key;
        }
        break;
    case 'r':
        if (!so->frozen && M("remove")) {
            set_argc(so, name, nargs, 1);
            rt_val key = set_lookup_key(args[0]);
            if (!set_discard_entry(so, key, set_key_hash(key))) rt_fail_key(args[0]);
            return rt_val_none();
        }
        break;
    case 's':
        if (M("symmetric_difference")) { set_argc(so, name, nargs, 1); return rt_val_set(set_symmetric_difference(so, args[0])); }
        if (!so->frozen && M("symmetric_difference_update")) { set_argc(so, name, nargs, 1); set_symdiff_update(so, args[0]); return rt_val_none(); }
        break;
    case 'u':
        if (M("union")) {
            rt_set *r = set_copy(so);
            for (int64_t i = 0; i < nargs; i++) if (!(rt_val_is_set(args[i]) && rt_val_set_ptr(args[i]) == so)) set_update_internal(r, args[i]);
            return rt_val_set(r);
        }
        if (!so->frozen && M("update")) {
            for (int64_t i = 0; i < nargs; i++) set_update_internal(so, args[i]);
            return rt_val_none();
        }
        break;
    default: break;
    }
#undef M
    rt_attr_err_suffix_hook = sg_fallback_suffix;
    rt_fail_fmt("AttributeError", "'%s' object has no attribute '%s'", so->frozen ? "frozenset" : "set", name);
}
