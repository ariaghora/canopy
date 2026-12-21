/* canopy runtime: interned names (rt_name/rt_wk), name->value tables (ntab), classes, MRO,
 * versioned MRO attribute cache, and instance allocation/field helpers.
 * Plain ISO C11. Included by runtime/rt_obj.c. */

/* ---------- interned names ---------- */

static const rt_name **name_tab;
static int64_t name_cap, name_len;

static uint64_t name_hash(const char *p, int64_t n)
{
    uint64_t h = 1469598103934665603ULL;
    for (int64_t i = 0; i < n; i++) h = (h ^ (unsigned char)p[i]) * 1099511628211ULL;
    return h ^ (h >> 29);
}

static void name_grow(void)
{
    int64_t ncap = name_cap ? name_cap * 2 : 128;
    const rt_name **nt = rt_alloc_kind((size_t)ncap * sizeof *nt, RT_GCK_PTRS);
    for (int64_t i = 0; i < name_cap; i++) {
        const rt_name *n = name_tab[i];
        if (!n) continue;
        uint64_t j = name_hash(n->s.p, n->s.len) & (uint64_t)(ncap - 1);
        while (nt[j]) j = (j + 1) & (uint64_t)(ncap - 1);
        nt[j] = n;
    }
    name_tab = nt;
    name_cap = ncap;
}

static bool obj_roots_done;
static void obj_roots_init(void);
static void rt_obj_run_finalizer(rt_obj *o);

const rt_name *rt_name_intern(rt_str s)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_lock_acquire(&rt_name_lock);
    if (!obj_roots_done) obj_roots_init();
    if ((name_len + 1) * 2 > name_cap) name_grow();
    uint64_t mask = (uint64_t)(name_cap - 1), j = name_hash(s.p, s.len) & mask;
    while (name_tab[j]) {
        const rt_name *n = name_tab[j];
        if (n->s.len == s.len && (s.len == 0 || memcmp(n->s.p, s.p, (size_t)s.len) == 0)) {
            if (mt) rt_lock_release(&rt_name_lock);
            return n;
        }
        j = (j + 1) & mask;
    }
    rt_name *n = rt_alloc_kind(sizeof *n, RT_GCK_PTR0);
    char *p = rt_alloc_atomic((size_t)s.len + 1);
    if (s.len) memcpy(p, s.p, (size_t)s.len);
    p[s.len] = 0;
    n->s = (rt_str){ p, s.len };
    rt_gc_wb(n);
    n->id = name_len++;
    n->py_hash = str_py_hash(n->s);
    n->dict_hash = mix64((uint64_t)n->py_hash);
    n->flags = (s.len >= 4 && p[0] == '_' && p[1] == '_' && p[s.len - 2] == '_' && p[s.len - 1] == '_') ? RT_NMF_DUNDER : 0u;
    n->wk = RT_WK_NONE;
    n->bm = 0;
    name_tab[j] = n;
    rt_gc_wb(&name_tab[j]);
    if (mt) rt_lock_release(&rt_name_lock);
    return n;
}

void rt_nm_init(const rt_name **dst, const rt_str_chunk *chunks, size_t nchunks, const uint16_t *lens)
{
    size_t idx = 0;
    for (size_t c = 0; c < nchunks; c++) {
        const char *p = chunks[c].data;
        uint32_t n = chunks[c].count;
        for (uint32_t j = 0; j < n; j++) {
            uint16_t len = lens[idx];
            dst[idx] = rt_name_intern((rt_str){ p, (int64_t)len });
            p += (size_t)len + 1;
            idx++;
        }
    }
}

const rt_name *rt_wk_names[RT_WK_COUNT];
bool rt_wk_inited;

static void rt_wk_reg(int k, const char *s, uint32_t extra_flags)
{
    rt_name *nm = (rt_name *)rt_name_c(s);
    nm->wk = (uint16_t)k;
    nm->flags |= extra_flags;
    rt_wk_names[k] = nm;
}

void rt_wk_init(void)
{
    if (rt_wk_inited) return;
    rt_wk_inited = true;
    if (!obj_roots_done) obj_roots_init();
    rt_wk_reg(RT_WK_SET, "__set__", 0u);
    rt_wk_reg(RT_WK_DELETE, "__delete__", 0u);
    rt_wk_reg(RT_WK_GET, "__get__", 0u);
    rt_wk_reg(RT_WK_DICT, "__dict__", RT_NMF_CLS_TAIL);
    rt_wk_reg(RT_WK_CLASS, "__class__", RT_NMF_CLS_TAIL);
    rt_wk_reg(RT_WK_GETATTR, "__getattr__", 0u);
    rt_wk_reg(RT_WK_GETATTRIBUTE, "__getattribute__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_SETATTR, "__setattr__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_DELATTR, "__delattr__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_HASH, "__hash__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_EQ, "__eq__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_NE, "__ne__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_LT, "__lt__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_LE, "__le__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_GT, "__gt__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_GE, "__ge__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_CALL, "__call__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_INIT, "__init__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_NEW, "__new__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_DEL, "__del__", 0u);
    rt_wk_reg(RT_WK_SLOTS, "__slots__", 0u);
    rt_wk_reg(RT_WK_MRO, "__mro__", RT_NMF_CLS_TAIL);
    rt_wk_reg(RT_WK_BASES, "__bases__", RT_NMF_CLS_TAIL);
    rt_wk_reg(RT_WK_NAME, "__name__", RT_NMF_CLS_TAIL);
    rt_wk_reg(RT_WK_QUALNAME, "__qualname__", RT_NMF_CLS_TAIL);
    rt_wk_reg(RT_WK_MODULE, "__module__", RT_NMF_CLS_TAIL);
    rt_wk_reg(RT_WK_DOC, "__doc__", RT_NMF_CLS_TAIL);
    rt_wk_reg(RT_WK_ANNOTATIONS, "__annotations__", 0u);
    rt_wk_reg(RT_WK_PREPARE, "__prepare__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_SUBCLASSHOOK, "__subclasshook__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_INIT_SUBCLASS, "__init_subclass__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_CLASS_GETITEM, "__class_getitem__", 0u);
    rt_wk_reg(RT_WK_SET_NAME, "__set_name__", 0u);
    rt_wk_reg(RT_WK_ITER, "__iter__", 0u);
    rt_wk_reg(RT_WK_NEXT, "__next__", 0u);
    rt_wk_reg(RT_WK_GETITEM, "__getitem__", 0u);
    rt_wk_reg(RT_WK_MISSING, "__missing__", 0u);
    rt_wk_reg(RT_WK_LEN, "__len__", 0u);
    rt_wk_reg(RT_WK_REPR, "__repr__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_STR, "__str__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_FORMAT, "__format__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_REDUCE, "__reduce__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_REDUCE_EX, "__reduce_ex__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_DIR, "__dir__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_GETSTATE, "__getstate__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_SIZEOF, "__sizeof__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_ISABSTRACTMETHOD, "__isabstractmethod__", 0u);
    rt_wk_reg(RT_WK_SELF, "__self__", 0u);
    rt_wk_reg(RT_WK_FUNC, "__func__", 0u);
    rt_wk_reg(RT_WK_THISCLASS, "__thisclass__", 0u);
    rt_wk_reg(RT_WK_SELF_CLASS, "__self_class__", 0u);
    rt_wk_reg(RT_WK_DEFAULTS, "__defaults__", 0u);
    rt_wk_reg(RT_WK_CODE, "__code__", 0u);
    rt_wk_reg(RT_WK_WEAKREF, "__weakref__", 0u);
    rt_wk_reg(RT_WK_MATCH_ARGS, "__match_args__", 0u);
    rt_wk_reg(RT_WK_MRO_METHOD, "mro", RT_NMF_CLS_TAIL);
    rt_wk_reg(RT_WK_FROMKEYS, "fromkeys", 0u);
    rt_wk_reg(RT_WK_MAKETRANS, "maketrans", RT_NMF_BUILTIN_CLS_ATTR);
    rt_wk_reg(RT_WK_FROM_BYTES, "from_bytes", RT_NMF_BUILTIN_CLS_ATTR);
    rt_wk_reg(RT_WK_FROMHEX, "fromhex", RT_NMF_BUILTIN_CLS_ATTR);
    rt_wk_reg(RT_WK_INSTANCECHECK, "__instancecheck__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_SUBCLASSCHECK, "__subclasscheck__", RT_NMF_CLS_BUILTIN);
    rt_wk_reg(RT_WK_INDEX, "__index__", 0u);
    rt_wk_reg(RT_WK_BOOL, "__bool__", 0u);
    rt_wk_reg(RT_WK_INT, "__int__", 0u);
    rt_wk_reg(RT_WK_FLOAT, "__float__", 0u);
    rt_wk_reg(RT_WK_BYTES, "__bytes__", 0u);
    rt_wk_reg(RT_WK_SETITEM, "__setitem__", 0u);
    rt_wk_reg(RT_WK_DELITEM, "__delitem__", 0u);
    rt_wk_reg(RT_WK_CONTAINS, "__contains__", 0u);
    rt_wk_reg(RT_WK_REVERSED, "__reversed__", 0u);
    rt_wk_reg(RT_WK_ADD, "__add__", 0u);
    rt_wk_reg(RT_WK_RADD, "__radd__", 0u);
    rt_wk_reg(RT_WK_IADD, "__iadd__", 0u);
    rt_wk_reg(RT_WK_SUB, "__sub__", 0u);
    rt_wk_reg(RT_WK_RSUB, "__rsub__", 0u);
    rt_wk_reg(RT_WK_MUL, "__mul__", 0u);
    rt_wk_reg(RT_WK_RMUL, "__rmul__", 0u);
    rt_wk_reg(RT_WK_TRUEDIV, "__truediv__", 0u);
    rt_wk_reg(RT_WK_RTRUEDIV, "__rtruediv__", 0u);
    rt_wk_reg(RT_WK_FLOORDIV, "__floordiv__", 0u);
    rt_wk_reg(RT_WK_RFLOORDIV, "__rfloordiv__", 0u);
    rt_wk_reg(RT_WK_MOD, "__mod__", 0u);
    rt_wk_reg(RT_WK_RMOD, "__rmod__", 0u);
    rt_wk_reg(RT_WK_DIVMOD, "__divmod__", 0u);
    rt_wk_reg(RT_WK_RDIVMOD, "__rdivmod__", 0u);
    rt_wk_reg(RT_WK_POW, "__pow__", 0u);
    rt_wk_reg(RT_WK_RPOW, "__rpow__", 0u);
    rt_wk_reg(RT_WK_LSHIFT, "__lshift__", 0u);
    rt_wk_reg(RT_WK_RLSHIFT, "__rlshift__", 0u);
    rt_wk_reg(RT_WK_RSHIFT, "__rshift__", 0u);
    rt_wk_reg(RT_WK_RRSHIFT, "__rrshift__", 0u);
    rt_wk_reg(RT_WK_AND, "__and__", 0u);
    rt_wk_reg(RT_WK_RAND, "__rand__", 0u);
    rt_wk_reg(RT_WK_OR, "__or__", 0u);
    rt_wk_reg(RT_WK_ROR, "__ror__", 0u);
    rt_wk_reg(RT_WK_XOR, "__xor__", 0u);
    rt_wk_reg(RT_WK_RXOR, "__rxor__", 0u);
    rt_wk_reg(RT_WK_MATMUL, "__matmul__", 0u);
    rt_wk_reg(RT_WK_RMATMUL, "__rmatmul__", 0u);
    rt_wk_reg(RT_WK_IMATMUL, "__imatmul__", 0u);
    rt_wk_reg(RT_WK_NEG, "__neg__", 0u);
    rt_wk_reg(RT_WK_POS, "__pos__", 0u);
    rt_wk_reg(RT_WK_INVERT, "__invert__", 0u);
    rt_wk_reg(RT_WK_ABS, "__abs__", 0u);
    rt_wk_reg(RT_WK_KEYS, "keys", 0u);
    rt_wk_reg(RT_WK_SORT, "sort", 0u);
    rt_wk_reg(RT_WK_UPDATE, "update", 0u);
}

const rt_name *rt_name_c(const char *s) { return rt_name_intern((rt_str){ s, (int64_t)strlen(s) }); }

const rt_name *rt_name_of_val(rt_val v)
{
    if (!rt_val_is_str(v)) rt_fail_fmt("TypeError", "attribute name must be string, not '%s'", tag_name(v));
    return rt_name_intern(*rt_val_str_ptr(v));
}

/* ---------- name -> value tables (instance extra tables, class extra tables, function attributes) ---------- */

const rt_name ntab_tomb = { { { { "", 0 }, -1 } }, -1, 0, 0, 0, 0 };
static _Thread_local ntab_ent ntab_dscratch;                        /* what ntab_find answers for a table in dict mode: a copy, valid until the next call */
static rt_val ntab_key(const rt_name *n) { return rt_val_str_ptr_val(&n->s); }   /* names are never freed: the key can point into one */

static uint64_t ntab_hash(const rt_name *n) { return ((uint64_t)n->id * 0x9E3779B97F4A7C15ULL) >> 32; }

static ntab_ent *ntab_find_unlocked(const ntab *t, const rt_name *n)
{
    if (!t || !t->cap) return NULL;
    uint64_t mask = (uint64_t)t->cap - 1, i = ntab_hash(n) & mask;
    for (;;) {
        ntab_ent *e = &t->ent[i];
        if (!e->name) return NULL;
        if (e->name == n) return e;
        i = (i + 1) & mask;
    }
}

ntab_ent *ntab_find(const ntab *t, const rt_name *n)
{
    if (!t) return NULL;
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(t);
    if (t->dict) {
        rt_dict *d = t->dict;
        if (mt) rt_obj_unlock(t);
        rt_val v;
        if (!dict_lookup_name(d, n, &v)) return NULL;
        ntab_dscratch.name = n;
        ntab_dscratch.v = v;
        return &ntab_dscratch;
    }
    ntab_ent *e = ntab_find_unlocked(t, n);
    if (mt) {
        if (!e) { rt_obj_unlock(t); return NULL; }
        ntab_dscratch = *e;
        rt_obj_unlock(t);
        return &ntab_dscratch;
    }
    return e;
}

static void ntab_insert_raw(ntab *t, const rt_name *n, rt_val v, int64_t seq)
{
    uint64_t mask = (uint64_t)t->cap - 1, i = ntab_hash(n) & mask;
    while (t->ent[i].name) i = (i + 1) & mask;
    t->ent[i].name = n;
    t->ent[i].v = v;
    t->ent[i].seq = seq;
    t->used++;
    rt_gc_wb_buf(t->ent, (size_t)t->cap * sizeof(ntab_ent), &t->ent[i]);
}

static void ntab_rehash(ntab *t)
{
    int64_t ncap = 4;
    while (ncap < (t->live + 2) * 2) ncap <<= 1;
    ntab_ent *old = t->ent;
    int64_t ocap = t->cap;
    t->ent = rt_alloc_kind((size_t)ncap * sizeof(ntab_ent), RT_GCK_NTAB_ENT);
    t->cap = ncap;
    t->used = 0;
    rt_gc_wb_small(t);
    uint64_t mask = (uint64_t)ncap - 1;
    for (int64_t i = 0; i < ocap; i++) {
        if (old[i].name && old[i].name != &ntab_tomb) {
            uint64_t j = ntab_hash(old[i].name) & mask;
            while (t->ent[j].name) j = (j + 1) & mask;
            t->ent[j] = old[i];
            t->used++;
        }
    }
}

void ntab_put(ntab **tp, const rt_name *n, rt_val v)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_lock_acquire(&rt_mro_lock);
    ntab *t = *tp;
    if (!t) {
        t = rt_alloc_kind(sizeof *t, RT_GCK_NTAB);
        *tp = t;
        rt_gc_wb_ntab_slot(tp);
    }
    if (mt) rt_lock_release(&rt_mro_lock);
    if (mt) rt_obj_lock(t);
    if (t->dict) {
        rt_dict *d = t->dict;
        if (mt) rt_obj_unlock(t);
        dict_set_name(d, n, v);
        return;
    }
    ntab_ent *e = ntab_find_unlocked(t, n);
    if (e) { e->v = v; rt_gc_wb_buf_val(t->ent, (size_t)t->cap * sizeof(ntab_ent), e, v); if (mt) rt_obj_unlock(t); return; }
    if ((t->used + 1) * 3 > t->cap * 2) ntab_rehash(t);
    ntab_insert_raw(t, n, v, t->next++);
    t->live++;
    if (mt) rt_obj_unlock(t);
}

static bool ntab_del(ntab *t, const rt_name *n)
{
    if (!t) return false;
    bool mt = rt_mt_is_active();
    if (mt) rt_obj_lock(t);
    if (t->dict) {
        rt_dict *d = t->dict;
        if (mt) rt_obj_unlock(t);
        return dict_delete_name(d, n);
    }
    ntab_ent *e = ntab_find_unlocked(t, n);
    if (!e) { if (mt) rt_obj_unlock(t); return false; }
    e->name = &ntab_tomb;
    t->live--;
    if (mt) rt_obj_unlock(t);
    return true;
}

/* ---------- classes and instances ---------- */

int cls_live;                                                          /* rt_cls.inc: set by the first class made at run time */
int abc_live;                                                          /* rt_core_abc.inc: _abc_init has run */
static bool descr_isabstract(rt_val d, rt_val *out);                          /* rt_descr.inc: property / classmethod / staticmethod `__isabstractmethod__` */
rt_list *cls_created;                                                  /* rt_cls.inc: every class made at run time, in creation order */

/* ---------- versioned MRO attribute lookup cache (plain ISO C11, GC-safe via sweep-hook clear) ---------- */
#define MRO_CACHE_BITS 14u
#define MRO_CACHE_SZ   (1u << MRO_CACHE_BITS)
#define MRO_CACHE_MASK (MRO_CACHE_SZ - 1u)
enum { MRO_MODE_OBJ = 0, MRO_MODE_CLASS = 1, MRO_MODE_METHOD = 2, MRO_MODE_HASH = 3 };
enum { MRO_RES_MISS = 0, MRO_RES_DATA_DESCR = 1, MRO_RES_NONDATA = 2 };
enum { MRO_HASH_IDENTITY = 0, MRO_HASH_UNHASHABLE = 1, MRO_HASH_CUSTOM = 2 };
typedef struct {
    uint64_t epoch;
    const rt_class *cls;
    const rt_name *name;
    rt_val val;
    uint8_t mode;
    uint8_t res;
} mro_cache_ent;
uint64_t rt_mro_epoch = 1;
static rt_atomic_u32 rt_mro_epoch_a = 1;
#define mro_epoch rt_mro_epoch
static mro_cache_ent mro_cache[MRO_CACHE_SZ];
static int getattribute_mutated = 0;
static int getattr_mutated = 0;
static int setattr_mutated = 0;

static inline uint32_t rt_mro_epoch_load(void)
{
    return rt_mt_is_active() ? (uint32_t)RT_ATOMIC_LOAD_ACQ(&rt_mro_epoch_a) : (uint32_t)rt_mro_epoch;
}

void rt_mro_cache_invalidate(void)
{
    bool mt = rt_mt_is_active();
    if (mt) rt_lock_acquire(&rt_mro_lock);
    if ((uint32_t)(++mro_epoch) == 0u) mro_epoch++;
    RT_ATOMIC_STORE_REL(&rt_mro_epoch_a, (uint32_t)mro_epoch);
    if (mt) rt_lock_release(&rt_mro_lock);
}

static void mro_cache_gc_clear(void)
{
    if ((uint32_t)(++mro_epoch) == 0u) mro_epoch++;
    RT_ATOMIC_STORE_REL(&rt_mro_epoch_a, (uint32_t)mro_epoch);
    memset(mro_cache, 0, sizeof mro_cache);
}

static inline uint32_t mro_cache_slot(const rt_class *c, const rt_name *n, uint8_t mode)
{
    uint64_t h = (((uint64_t)(uintptr_t)c >> 4) * 0x9E3779B97F4A7C15ULL)
               ^ ((uint64_t)n->id * 0xBF58476D1CE4E5B9ULL)
               ^ ((uint64_t)mode * 0x94D049BB133111EBULL);
    return (uint32_t)((h ^ (h >> 32)) & MRO_CACHE_MASK);
}

/* The C3 linearisation of c (CPython's type.mro): c, then the merge of the bases' mros and the list of bases. */
static void class_compute_mro(rt_class *c)
{
    int32_t nb = c->nbases, total = 1;
    for (int32_t i = 0; i < nb; i++) total += c->bases[i]->nmro;
    rt_class **out = rt_alloc_kind((size_t)(total + 1) * sizeof *out, RT_GCK_PTRS);
    int32_t n = 0;
    out[n++] = c;
    if (nb == 1) {
        for (int32_t i = 0; i < c->bases[0]->nmro; i++) out[n++] = c->bases[0]->mro[i];
    } else if (nb > 1) {
        for (int32_t i = 0; i < nb; i++)
            for (int32_t j = i + 1; j < nb; j++)
                if (c->bases[i] == c->bases[j]) rt_fail_fmt("TypeError", "duplicate base class %s", c->bases[i]->name);
        int32_t nl = nb + 1;
        rt_class ***lists = rt_alloc((size_t)nl * sizeof *lists);
        int32_t *len = rt_alloc_atomic((size_t)nl * sizeof *len), *pos = rt_alloc_atomic((size_t)nl * sizeof *pos);
        for (int32_t i = 0; i < nb; i++) { lists[i] = c->bases[i]->mro; len[i] = c->bases[i]->nmro; pos[i] = 0; }
        lists[nb] = rt_alloc((size_t)nb * sizeof(rt_class *));
        for (int32_t i = 0; i < nb; i++) lists[nb][i] = c->bases[i];
        len[nb] = nb;
        pos[nb] = 0;
        for (;;) {
            bool any = false;
            rt_class *cand = NULL;
            for (int32_t i = 0; i < nl && !cand; i++) {
                if (pos[i] >= len[i]) continue;
                any = true;
                rt_class *h = lists[i][pos[i]];
                bool bad = false;
                for (int32_t j = 0; j < nl && !bad; j++)
                    for (int32_t k = pos[j] + 1; k < len[j]; k++) if (lists[j][k] == h) { bad = true; break; }
                if (!bad) cand = h;
            }
            if (!any) break;
            if (!cand) {
                size_t mark = g_sb.len;
                sb_puts("Cannot create a consistent method resolution order (MRO) for bases ");
                for (int32_t i = 0; i < nb; i++) { if (i) sb_puts(", "); sb_puts(c->bases[i]->name); }
                rt_fail_str("TypeError", sb_take(mark));
            }
            out[n++] = cand;
            for (int32_t j = 0; j < nl; j++) if (pos[j] < len[j] && lists[j][pos[j]] == cand) pos[j]++;
        }
    }
    rt_gc_wb_range(out, (size_t)n * sizeof *out);
    c->mro = out;
    c->nmro = n;
    for (int32_t k = 0; k < n; k++) {
        if (out[k]->size > c->size) c->size = out[k]->size;
        if (out[k] == &rt_exc_BaseException) c->is_exc = 1;
    }
}

#undef class_ready
void class_ready(rt_class *c)
{
    if (c->ready & RT_CLS_READY) return;
    bool mt = rt_mt_is_active();
    if (mt) {
        rt_lock_acquire(&rt_mro_lock);
        if (c->ready & RT_CLS_READY) { rt_lock_release(&rt_mro_lock); return; }
    }
    c->ready |= RT_CLS_READY;
    rt_gc_register_class(c);
    for (int32_t i = 0; i < c->nbases; i++) class_ready(c->bases[i]);
    class_compute_mro(c);
    for (int32_t i = 0; i < c->nfields; i++) c->fields[i].id = rt_name_c(c->fields[i].name);
    for (int32_t i = 0; i < c->nslots; i++) {
        c->slots[i].id = rt_name_c(c->slots[i].name);
        if (c->slots[i].init_fn) {
            c->slots[i].fn = rt_val_func(c->slots[i].init_fn);
            c->slots[i].init_fn = NULL;
        }
    }
    for (int32_t i = 0; i < c->ncattrs; i++) {
        c->cattrs[i].id = rt_name_c(c->cattrs[i].name);
        if (c->cattrs[i].init_fn) {
            c->cattrs[i].value = rt_val_func(c->cattrs[i].init_fn);
            c->cattrs[i].init_fn = NULL;
        }
    }
    for (int32_t i = 0; i < c->nslots; i++) {
        c->slots[i].shadow = 0;
        for (int32_t k = 0; k < c->nfields; k++) if (c->fields[k].id == c->slots[i].id) c->slots[i].shadow = 1;
    }
    for (int32_t k = 0; k < c->nmro; k++) {
        if (c->mro[k]->nfields > 0) { c->ready |= RT_CLS_HAS_FIELDS; break; }
    }
    for (int32_t k = 0; k < c->nmro; k++) {
        if (c->mro[k]->ready & RT_CLS_MODULE) { c->ready |= RT_CLS_MODULE; break; }
    }
    if (!(c->ready & RT_CLS_HAS_DEL)) {
        const rt_name *dn = rt_wk(RT_WK_DEL);
        for (int32_t k = 0; k < c->nmro; k++) {
            rt_class *m = c->mro[k];
            if (m->ready & RT_CLS_HAS_DEL) { c->ready |= RT_CLS_HAS_DEL; break; }
            for (int32_t i = 0; i < m->nslots; i++) {
                if (m->slots[i].id == dn && m->slots[i].set) { c->ready |= RT_CLS_HAS_DEL; break; }
            }
            if (c->ready & RT_CLS_HAS_DEL) break;
            if (m->extra && ntab_find((const ntab *)m->extra, dn)) { c->ready |= RT_CLS_HAS_DEL; break; }
        }
    }
    if (!(c->ready & RT_CLS_HAS_GETATTRIBUTE)) {
        const rt_name *gn = rt_wk(RT_WK_GETATTRIBUTE);
        for (int32_t k = 0; k < c->nmro; k++) {
            rt_class *m = c->mro[k];
            if (m->ready & RT_CLS_HAS_GETATTRIBUTE) { c->ready |= RT_CLS_HAS_GETATTRIBUTE; break; }
            for (int32_t i = 0; i < m->nslots; i++) {
                if (m->slots[i].id == gn && m->slots[i].set) { c->ready |= RT_CLS_HAS_GETATTRIBUTE; break; }
            }
            if (c->ready & RT_CLS_HAS_GETATTRIBUTE) break;
            if (m->extra && ntab_find((const ntab *)m->extra, gn)) { c->ready |= RT_CLS_HAS_GETATTRIBUTE; break; }
        }
    }
    if (!(c->ready & RT_CLS_HAS_GETATTR)) {
        const rt_name *ga = rt_wk(RT_WK_GETATTR);
        for (int32_t k = 0; k < c->nmro; k++) {
            rt_class *m = c->mro[k];
            if (m->ready & RT_CLS_HAS_GETATTR) { c->ready |= RT_CLS_HAS_GETATTR; break; }
            for (int32_t i = 0; i < m->nslots; i++) {
                if (m->slots[i].id == ga && m->slots[i].set) { c->ready |= RT_CLS_HAS_GETATTR; break; }
            }
            if (c->ready & RT_CLS_HAS_GETATTR) break;
            if (m->extra && ntab_find((const ntab *)m->extra, ga)) { c->ready |= RT_CLS_HAS_GETATTR; break; }
        }
    }
    if (!(c->ready & RT_CLS_HAS_SETATTR)) {
        const rt_name *sa = rt_wk(RT_WK_SETATTR);
        for (int32_t k = 0; k < c->nmro; k++) {
            rt_class *m = c->mro[k];
            if (m->ready & RT_CLS_HAS_SETATTR) { c->ready |= RT_CLS_HAS_SETATTR; break; }
            for (int32_t i = 0; i < m->nslots; i++) {
                if (m->slots[i].id == sa && m->slots[i].set) { c->ready |= RT_CLS_HAS_SETATTR; break; }
            }
            if (c->ready & RT_CLS_HAS_SETATTR) break;
            if (m->extra && ntab_find((const ntab *)m->extra, sa)) { c->ready |= RT_CLS_HAS_SETATTR; break; }
        }
    }
    if (!(c->ready & RT_CLS_GC_EXACT) && c->size > sizeof(rt_obj)) {
        if (c->nfields > 0) {
            bool ok = true;
            for (int32_t i = 0; i < c->nfields; i++) {
                if (c->fields[i].offset != (int32_t)(sizeof(rt_obj) + (size_t)i * sizeof(rt_val))) {
                    ok = false;
                    break;
                }
            }
            if (ok && sizeof(rt_obj) + (size_t)c->nfields * sizeof(rt_val) <= c->size) {
                c->ready |= RT_CLS_GC_EXACT;
            }
        } else if (c->nmro > 1) {
            bool all_exact = true;
            bool found = false;
            uint32_t max_nv = 0;
            uint32_t max_np = 0;
            bool has_ptrs = false;
            for (int32_t k = 1; k < c->nmro; k++) {
                rt_class *m = c->mro[k];
                if (m->size <= sizeof(rt_obj)) continue;
                found = true;
                if (!(m->ready & RT_CLS_GC_EXACT)) { all_exact = false; break; }
                uint32_t mnv = (uint32_t)((m->ready >> RT_CLS_GC_VALS_SHIFT) & RT_CLS_GC_VALS_MASK);
                if (mnv == 0 && m->nfields > 0) mnv = (uint32_t)m->nfields;
                uint32_t mnp = (uint32_t)((m->ready >> RT_CLS_GC_PTRS_SHIFT) & RT_CLS_GC_PTRS_MASK);
                if ((has_ptrs || mnp > 0) && max_nv != mnv && (has_ptrs || max_nv > 0)) {
                    all_exact = false;
                    break;
                }
                if (mnp > 0) has_ptrs = true;
                if (mnv > max_nv) max_nv = mnv;
                if (mnp > max_np) max_np = mnp;
            }
            if (found && all_exact && max_nv <= RT_CLS_GC_VALS_MASK && max_np <= RT_CLS_GC_PTRS_MASK &&
                sizeof(rt_obj) + (size_t)max_nv * sizeof(rt_val) + (size_t)max_np * sizeof(void *) <= c->size) {
                c->ready |= RT_CLS_GC_EXACT | RT_CLS_GC_VALS(max_nv) | RT_CLS_GC_PTRS(max_np);
            }
        }
    }
    rt_gc_class_wb(c);
    if (mt) rt_lock_release(&rt_mro_lock);
}
#define class_ready(c) rt_class_ready_inline(c)

rt_slot *rt_class_slot(rt_class *c, const rt_name *n)
{
    class_ready(c);
    for (int32_t i = 0; i < c->nslots; i++) if (c->slots[i].id == n) return &c->slots[i];
    return NULL;
}

static rt_field *rt_class_field(rt_class *c, const rt_name *n)
{
    class_ready(c);
    for (int32_t i = 0; i < c->nfields; i++) if (c->fields[i].id == n) return &c->fields[i];
    return NULL;
}

static rt_cattr *rt_class_cattr(rt_class *c, const rt_name *n)
{
    class_ready(c);
    for (int32_t i = 0; i < c->ncattrs; i++) if (c->cattrs[i].id == n) return &c->cattrs[i];
    return NULL;
}

rt_obj *rt_obj_new(rt_class *c, size_t size)
{
    if (!obj_roots_done) obj_roots_init();
    class_ready(c);
    if (size < sizeof(rt_obj)) size = sizeof(rt_obj);
    rt_obj *o = (size == sizeof(rt_obj) || ((c->ready & RT_CLS_GC_EXACT) && size == c->size))
        ? rt_alloc_kind(size, RT_GCK_OBJ_PLAIN)
        : rt_alloc(size);
    o->cls = c;
    if (c->ready & RT_CLS_HAS_DEL) {
        rt_gc_set_finalizer_runner(rt_obj_run_finalizer);
        rt_gc_register_finalizer(o);
    }
    return o;
}

void rt_class_define(rt_class *c, const char *const *method_names, rt_val *funcs, int64_t n)
{
    for (int64_t k = 0; k < n; k++) {
        rt_slot *s = rt_class_slot(c, rt_name_c(method_names[k]));
        if (!s) rt_fail_fmt("SystemError", "class %s has no method slot '%s'", c->name, method_names[k]);
        s->fn = funcs[k];
        s->set = 1;
        if (strcmp(method_names[k], "__del__") == 0) {
            c->ready |= RT_CLS_HAS_DEL;
            rt_gc_mark_subclasses_del(c);
        }
        if (strcmp(method_names[k], "__getattribute__") == 0) {
            c->ready |= RT_CLS_HAS_GETATTRIBUTE;
        }
        if (strcmp(method_names[k], "__getattr__") == 0) {
            c->ready |= RT_CLS_HAS_GETATTR;
        }
        if (strcmp(method_names[k], "__setattr__") == 0) {
            c->ready |= RT_CLS_HAS_SETATTR;
        }
    }
    rt_gc_class_wb(c);
    rt_mro_cache_invalidate();
}

rt_val rt_class_set_names(rt_val cv)
{
    if (!rt_val_is_class(cv)) return rt_val_none();
    rt_class *c = rt_val_class_ptr(cv);
    class_ready(c);
    const rt_name *n_sn = rt_wk(RT_WK_SET_NAME);
    for (int32_t i = 0; i < c->ncattrs; i++) {
        if (!c->cattrs[i].present || !rt_val_is_obj(c->cattrs[i].value)) continue;
        rt_val sn;
        if (mro_method(rt_val_obj_ptr(c->cattrs[i].value)->cls, n_sn, &sn)) {
            rt_val args[2] = { cv, rt_val_str(c->cattrs[i].id->s) };
            call_self(sn, c->cattrs[i].value, args, 2);
        }
    }
    return rt_val_none();
}

rt_bool rt_class_is_subclass(rt_class *c, rt_class *base)
{
    if (c == base) return true;
    class_ready(c);
    for (int32_t k = 1; k < c->nmro; k++) if (c->mro[k] == base) return true;
    return false;
}

rt_bool rt_val_isinstance_class(rt_val v, rt_class *c) { return rt_val_is_obj(v) && rt_class_is_subclass(rt_val_obj_ptr(v)->cls, c); }

/* the first method named n along the mro of c (a slot that is set); *fn is the function */
bool mro_method(rt_class *c, const rt_name *n, rt_val *fn)
{
    class_ready(c);
    uint32_t slot = mro_cache_slot(c, n, MRO_MODE_METHOD);
    bool mt = rt_mt_is_active();
    if (mt) rt_lock_acquire(&rt_mro_lock);
    mro_cache_ent *ce = &mro_cache[slot];
    if (ce->epoch == mro_epoch && ce->cls == c && ce->name == n && ce->mode == MRO_MODE_METHOD) {
        if (ce->res) { *fn = ce->val; if (mt) rt_lock_release(&rt_mro_lock); return true; }
        if (mt) rt_lock_release(&rt_mro_lock);
        return false;
    }
    if (mt) rt_lock_release(&rt_mro_lock);
    rt_val found_val = RT_VAL_NONE_INIT;
    uint8_t found = 0;
    for (int32_t k = 0; k < c->nmro; k++) {
        rt_class *m = c->mro[k];
        for (int32_t i = 0; i < m->nslots; i++) if (m->slots[i].id == n && m->slots[i].set) { found_val = m->slots[i].fn; found = 1; goto done; }
        if (m->extra) {                                     /* a function put on the class at run time (a class made by type(), or C.f = g) */
            const ntab_ent *e = ntab_find((const ntab *)m->extra, n);
            if (e && !rt_val_is_none(e->v)) { found_val = e->v; found = 1; goto done; }
        }
        if (rt_cls_ops && rt_cls_ops->pl_member(m, n, &found_val)) { found = 1; goto done; }   /* the special methods of a builtin type on the mro */
    }
done:
    if (mt) rt_lock_acquire(&rt_mro_lock);
    ce = &mro_cache[slot];
    ce->epoch = mro_epoch;
    ce->cls = c;
    ce->name = n;
    ce->val = found_val;
    ce->mode = MRO_MODE_METHOD;
    ce->res = found;
    if (mt) rt_lock_release(&rt_mro_lock);
    if (found) { *fn = found_val; return true; }
    return false;
}

/* which user class an attribute error is about, for the "Did you mean" of an uncaught one (rt_suggest.inc); sg_hint_recv is the instance when known */
static const rt_class *sg_hint_cls;
static rt_val sg_hint_recv;
void rt_attr_fail_obj(const rt_class *c, const char *name)
{
    sg_hint_cls = c;
    sg_hint_recv = rt_val_none();
    rt_fail_fmt("AttributeError", "'%s' object has no attribute '%s'", c->name, name);
}
void rt_attr_fail_class(const rt_class *c, const char *name)
{
    sg_hint_cls = c;
    sg_hint_recv = rt_val_none();
    rt_fail_fmt("AttributeError", "type object '%s' has no attribute '%s'", c->name, name);
}

static rt_val *field_ref(rt_obj *o, const rt_field *f) { return (rt_val *)((char *)o + f->offset); }
static bool field_present(const rt_obj *o, const rt_field *f) { return f->present_offset < 0 || *((const uint8_t *)o + f->present_offset) != 0; }
static void field_set_present(rt_obj *o, const rt_field *f, uint8_t flag) { if (f->present_offset >= 0) *((uint8_t *)o + f->present_offset) = flag; }

