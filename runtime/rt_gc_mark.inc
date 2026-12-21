/* canopy runtime: page-local FIFO marking, exact RT_GCK_* tracers, conservative stack/root scanning,
 * and generational remembered-set scanning.
 * Plain ISO C11. Included by runtime/rt_gc.c after rt_gc_alloc.inc. */

/* ---------- marking ---------- */

static void gc_mark_push_grow(const char *base, size_t size, uint8_t kind);

static inline void gc_mark_push(const char *base, size_t size, uint8_t kind)
{
    if (gc_mstack_len < gc_mstack_cap) {
        gc_mstack[gc_mstack_len].base = base;
        gc_mstack[gc_mstack_len].size = size;
        gc_mstack[gc_mstack_len].kind = kind;
        gc_mstack_len++;
        return;
    }
    gc_mark_push_grow(base, size, kind);
}

static void gc_mark_push_grow(const char *base, size_t size, uint8_t kind)
{
    size_t nc = gc_mstack_cap ? gc_mstack_cap * 2 : 1024;
    gc_mark_item *nm = realloc(gc_mstack, nc * sizeof *nm);
    if (!nm) {
        gc_mark_overflow = 1;
        return;
    }
    gc_mstack = nm;
    gc_mstack_cap = nc;
    gc_mstack[gc_mstack_len].base = base;
    gc_mstack[gc_mstack_len].size = size;
    gc_mstack[gc_mstack_len].kind = kind;
    gc_mstack_len++;
}

static void gc_prepare_pq(void)
{
    size_t need = gc_npages + 16u;
    if (!gc_pq || gc_pq_mask + 1u < need) {
        size_t cap = 64u;
        while (cap < need) cap <<= 1;
        gc_page **npq = realloc(gc_pq, cap * sizeof *npq);
        if (npq) {
            gc_pq = npq;
            gc_pq_mask = cap - 1u;
        }
    }
    gc_pq_head = 0;
    gc_pq_tail = 0;
    gc_pq_overflow = 0;
}

static inline void gc_pq_push(gc_page *p)
{
    if (gc_pq && (gc_pq_tail - gc_pq_head) <= gc_pq_mask) {
        gc_pq[gc_pq_tail & gc_pq_mask] = p;
        gc_pq_tail++;
    } else {
        gc_pq_overflow = 1;
    }
}


static inline void gc_mark_small(gc_page *p, uintptr_t addr)
{
    size_t idx = gc_page_slot_idx(p, addr);
    if (idx >= p->h.nslots) return;
    size_t w = idx >> 6;
    uint64_t bit = (uint64_t)1 << (idx & 63);
    gc_bit_pair *bp = gc_page_bp(p, w);
    if (!((bp->alloc & ~bp->mark) & bit)) return;
    bp->mark |= bit;
    if (!p->h.atomic && !p->h.on_queue) {
        p->h.on_queue = 1;
        gc_pq_push(p);
    }
}

static void gc_mark_large(uintptr_t addr)
{
    size_t lo = 0, hi = gc_mark_large_len;
    gc_large **arr = gc_mark_large_arr;
    if (!arr || hi == 0) return;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        uintptr_t base = (uintptr_t)(arr[mid] + 1);
        if (base <= addr) lo = mid + 1;
        else hi = mid;
    }
    if (lo > 0) {
        gc_large *l = arr[lo - 1];
        uintptr_t base = (uintptr_t)(l + 1);
        if (addr >= base && addr < base + l->h.size) {
            if (!l->h.wb.mark) {
                l->h.wb.mark = 1;
                if (!l->h.wb.atomic) gc_mark_push((const char *)base, l->h.size, l->h.wb.kind);
            }
        }
    }
}

static void gc_mark_ptr(uintptr_t addr)
{
    if (((addr >> 48) - 2u) <= 2u) addr &= (uintptr_t)RT_PTR_MASK;
    if (addr < gc_mark_min || addr >= gc_mark_max) return;
    if (gc_flat_complete && gc_mark_fbits) {
        uintptr_t foff = addr - gc_flat_base;
        if (foff < gc_flat_span) {
            size_t pg = (size_t)(foff >> GC_PAGE_SHIFT);
            uint64_t pbit = (uint64_t)1 << (pg & 63u);
            if (RT_ATOMIC_LOAD_RELAXED(&gc_mark_fbits[pg >> 6]) & pbit) {
                gc_page *p = (gc_page *)(addr & ~(uintptr_t)(GC_PAGE_TOTAL - 1u));
                size_t poff = (size_t)(addr & (GC_PAGE_TOTAL - 1u));
                if (poff >= GC_PAGE_BASE_OFF && poff < p->h.end_off) {
                    gc_mark_small(p, addr);
                }
                return;
            }
            if (RT_ATOMIC_LOAD_RELAXED(&gc_flat_bits[pg >> 6]) & pbit) return;
        }
    } else if (gc_pdir) {
        uintptr_t key = (addr >> GC_PAGE_SHIFT) + 1u;
        size_t i = gc_hash_uptr(key) & gc_pdir_mask;
        for (;;) {
            gc_pdir_ent *e = &gc_pdir[i];
            if (e->key == 0) break;
            if (e->key == key) {
                gc_page *p = e->p;
                if (p && addr >= (uintptr_t)p->h.base && addr < (uintptr_t)p->h.end) {
                    gc_mark_small(p, addr);
                    return;
                }
                break;
            }
            i = (i + 1) & gc_pdir_mask;
        }
    }
    if (gc_mark_large_len > 0 && addr >= gc_mark_lmin && addr < gc_mark_lmax) {
        gc_mark_large(addr);
    }
}

static inline int gc_large_arr_is_marked(gc_large *const *arr, size_t n, uintptr_t addr)
{
    if (!arr || n == 0) return 0;
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        uintptr_t base = (uintptr_t)(arr[mid] + 1);
        if (base <= addr) lo = mid + 1;
        else hi = mid;
    }
    if (lo > 0) {
        gc_large *l = arr[lo - 1];
        uintptr_t base = (uintptr_t)(l + 1);
        if (addr >= base && addr < base + l->h.size) return l->h.wb.mark != 0;
    }
    return 0;
}

static inline int gc_large_arr_dead(gc_large *const *arr, size_t n, uintptr_t addr)
{
    if (!arr || n == 0) return -1;
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        uintptr_t base = (uintptr_t)(arr[mid] + 1);
        if (base <= addr) lo = mid + 1;
        else hi = mid;
    }
    if (lo > 0) {
        gc_large *l = arr[lo - 1];
        uintptr_t base = (uintptr_t)(l + 1);
        if (addr >= base && addr < base + l->h.size) return l->h.wb.mark == 0 ? 1 : 0;
    }
    return -1;
}

int rt_gc_is_marked(const void *ptr)
{
    uintptr_t addr = (uintptr_t)ptr;
    if (addr < gc_min_addr || addr >= gc_max_addr) return 0;
    if (gc_flat_complete) {
        uintptr_t foff = addr - gc_flat_base;
        if (foff < gc_flat_span) {
            size_t pg = (size_t)(foff >> GC_PAGE_SHIFT);
            if ((RT_ATOMIC_LOAD_RELAXED(&gc_flat_bits[pg >> 6]) >> (pg & 63u)) & 1u) {
                gc_page *p = (gc_page *)(addr & ~(uintptr_t)(GC_PAGE_TOTAL - 1u));
                size_t poff = (size_t)(addr & (GC_PAGE_TOTAL - 1u));
                if (poff >= GC_PAGE_BASE_OFF && poff < p->h.end_off) {
                    size_t idx = gc_page_slot_idx(p, addr);
                    return idx < p->h.nslots && ((gc_page_bp(p, idx >> 6)->mark >> (idx & 63)) & 1u) != 0;
                }
                return 0;
            }
        }
    } else if (gc_pdir) {
        uintptr_t key = (addr >> GC_PAGE_SHIFT) + 1u;
        size_t i = gc_hash_uptr(key) & gc_pdir_mask;
        for (;;) {
            gc_pdir_ent *e = &gc_pdir[i];
            if (e->key == 0) break;
            if (e->key == key) {
                gc_page *p = e->p;
                if (p && addr >= (uintptr_t)p->h.base && addr < (uintptr_t)p->h.end) {
                    size_t idx = gc_page_slot_idx(p, addr);
                    return idx < p->h.nslots && ((gc_page_bp(p, idx >> 6)->mark >> (idx & 63)) & 1u) != 0;
                }
                break;
            }
            i = (i + 1) & gc_pdir_mask;
        }
    }
    if (gc_nlarge > 0 && addr >= gc_large_min && addr < gc_large_max) {
        if (gc_large_arr_is_marked(gc_old_large_sorted, gc_old_large_len, addr)) return 1;
        if (gc_large_arr_is_marked(gc_young_large, gc_young_large_len, addr)) return 1;
    }
    return 0;
}

int rt_gc_is_dead(const void *ptr)
{
    if (!ptr) return 0;
    uintptr_t addr = (uintptr_t)ptr;
    if (addr < gc_min_addr || addr >= gc_max_addr) return 0;
    if (gc_flat_complete) {
        uintptr_t foff = addr - gc_flat_base;
        if (foff < gc_flat_span) {
            size_t pg = (size_t)(foff >> GC_PAGE_SHIFT);
            if ((RT_ATOMIC_LOAD_RELAXED(&gc_flat_bits[pg >> 6]) >> (pg & 63u)) & 1u) {
                gc_page *p = (gc_page *)(addr & ~(uintptr_t)(GC_PAGE_TOTAL - 1u));
                size_t poff = (size_t)(addr & (GC_PAGE_TOTAL - 1u));
                if (poff >= GC_PAGE_BASE_OFF && poff < p->h.end_off) {
                    size_t idx = gc_page_slot_idx(p, addr);
                    return idx < p->h.nslots && ((gc_page_bp(p, idx >> 6)->mark >> (idx & 63)) & 1u) == 0;
                }
                return 0;
            }
        }
    } else if (gc_pdir) {
        uintptr_t key = (addr >> GC_PAGE_SHIFT) + 1u;
        size_t i = gc_hash_uptr(key) & gc_pdir_mask;
        for (;;) {
            gc_pdir_ent *e = &gc_pdir[i];
            if (e->key == 0) break;
            if (e->key == key) {
                gc_page *p = e->p;
                if (p && addr >= (uintptr_t)p->h.base && addr < (uintptr_t)p->h.end) {
                    size_t idx = gc_page_slot_idx(p, addr);
                    return idx < p->h.nslots && ((gc_page_bp(p, idx >> 6)->mark >> (idx & 63)) & 1u) == 0;
                }
                break;
            }
            i = (i + 1) & gc_pdir_mask;
        }
    }
    if (gc_nlarge > 0 && addr >= gc_large_min && addr < gc_large_max) {
        int st = gc_large_arr_dead(gc_old_large_sorted, gc_old_large_len, addr);
        if (st >= 0) return st;
        st = gc_large_arr_dead(gc_young_large, gc_young_large_len, addr);
        if (st >= 0) return st;
        if (gc_young_large_len != gc_nyoung_large) {
            for (gc_large *l = gc_young_large_list; l; l = l->h.next) {
                uintptr_t base = (uintptr_t)(l + 1);
                if (addr >= base && addr < base + l->h.size) return l->h.wb.mark == 0 ? 1 : 0;
            }
        }
    }
    return 0;
}

static void gc_scan_range(const void *base, size_t size)
{
    const unsigned char *p = (const unsigned char *)base;
    size_t n = size / sizeof(uintptr_t);
    uintptr_t lo = gc_mark_min;
    uintptr_t span = gc_mark_max > lo ? gc_mark_max - lo : 0u;
    if (span == 0u) return;
    if (gc_flat_complete && gc_mark_fbits) {
        uintptr_t fbase = gc_flat_base;
        uintptr_t fspan = gc_flat_span;
        const rt_atomic_u64 *fbits = gc_mark_fbits;
        uintptr_t lmin = gc_mark_lmin;
        uintptr_t lspan = (gc_mark_large_len > 0 && gc_mark_lmax > lmin) ? gc_mark_lmax - lmin : 0u;
        for (size_t i = 0; i < n; i++) {
            uintptr_t w;
            memcpy(&w, p + i * sizeof(uintptr_t), sizeof w);
            if (((w >> 48) - 2u) <= 2u) w &= (uintptr_t)RT_PTR_MASK;
            if (w - lo >= span) continue;
            uintptr_t foff = w - fbase;
            if (foff < fspan) {
                size_t pg = (size_t)(foff >> GC_PAGE_SHIFT);
                uint64_t pbit = (uint64_t)1 << (pg & 63u);
                if (RT_ATOMIC_LOAD_RELAXED(&fbits[pg >> 6]) & pbit) {
                    gc_page *gp = (gc_page *)(w & ~(uintptr_t)(GC_PAGE_TOTAL - 1u));
                    size_t poff = (size_t)(w & (GC_PAGE_TOTAL - 1u));
                    if (poff >= GC_PAGE_BASE_OFF && poff < gp->h.end_off) {
                        gc_mark_small(gp, w);
                    }
                    continue;
                }
                if (lspan && (RT_ATOMIC_LOAD_RELAXED(&gc_flat_bits[pg >> 6]) & pbit)) continue;
            }
            if (lspan && (w - lmin) < lspan) gc_mark_large(w);
        }
        return;
    }
    for (size_t i = 0; i < n; i++) {
        uintptr_t w;
        memcpy(&w, p + i * sizeof(uintptr_t), sizeof w);
        if (((w >> 48) - 2u) <= 2u) w &= (uintptr_t)RT_PTR_MASK;
        if (w - lo < span) gc_mark_ptr(w);
    }
}

typedef struct {
    uintptr_t lo;
    uintptr_t span;
    uintptr_t fbase;
    uintptr_t fspan;
    const rt_atomic_u64 *fbits;
    uintptr_t lmin;
    uintptr_t lspan;
    int flat;
} gc_scan_ctx;

static inline void gc_init_scan_ctx(gc_scan_ctx *c)
{
    uintptr_t lo = gc_mark_min;
    c->lo = lo;
    c->span = gc_mark_max > lo ? gc_mark_max - lo : 0u;
    c->fbase = gc_flat_base;
    c->fspan = gc_flat_span;
    c->fbits = gc_mark_fbits;
    c->lmin = gc_mark_lmin;
    c->lspan = (gc_mark_large_len > 0 && gc_mark_lmax > gc_mark_lmin) ? gc_mark_lmax - gc_mark_lmin : 0u;
    c->flat = gc_flat_complete && gc_mark_fbits != NULL;
}

static inline void gc_mark_word_ctx(const gc_scan_ctx *c, uintptr_t w)
{
    if (w - c->lo >= c->span) return;
    if (c->flat) {
        uintptr_t foff = w - c->fbase;
        if (foff < c->fspan) {
            size_t pg = (size_t)(foff >> GC_PAGE_SHIFT);
            uint64_t pbit = (uint64_t)1 << (pg & 63u);
            if (RT_ATOMIC_LOAD_RELAXED(&c->fbits[pg >> 6]) & pbit) {
                gc_page *gp = (gc_page *)(w & ~(uintptr_t)(GC_PAGE_TOTAL - 1u));
                size_t poff = (size_t)(w & (GC_PAGE_TOTAL - 1u));
                if (poff >= GC_PAGE_BASE_OFF && poff < gp->h.end_off) {
                    gc_mark_small(gp, w);
                }
                return;
            }
            if (c->lspan && (RT_ATOMIC_LOAD_RELAXED(&gc_flat_bits[pg >> 6]) & pbit)) return;
        }
        if (c->lspan && (w - c->lmin) < c->lspan) gc_mark_large(w);
        return;
    }
    gc_mark_ptr(w);
}

static inline void gc_mark_val_ctx(const gc_scan_ctx *c, rt_val v)
{
    if (rt_val_is_ptr(v)) {
        gc_mark_word_ctx(c, (uintptr_t)rt_val_ptr(v));
    }
}

static inline void gc_scan_obj_exact(const gc_scan_ctx *c, const void *ptr, size_t sz, uint8_t kind)
{
    switch (kind) {
    case RT_GCK_PTR0:
        gc_mark_word_ctx(c, (uintptr_t)(*(const void *const *)ptr));
        return;
    case RT_GCK_VALS: {
        size_t nv = sz / sizeof(rt_val);
        const rt_val *vs = (const rt_val *)ptr;
        for (size_t i = 0; i < nv; i++) gc_mark_val_ctx(c, vs[i]);
        return;
    }
    case RT_GCK_TUPLE: {
        const rt_tuple *t = (const rt_tuple *)ptr;
        int64_t n = t->len;
        for (int64_t i = 0; i < n; i++) gc_mark_val_ctx(c, t->items[i]);
        return;
    }
    case RT_GCK_LIST:
        gc_mark_word_ctx(c, (uintptr_t)((const rt_list *)ptr)->u.v);
        return;
    case RT_GCK_DICT: {
        const rt_dict *d = (const rt_dict *)ptr;
        gc_mark_word_ctx(c, (uintptr_t)d->ent);
        gc_mark_word_ctx(c, (uintptr_t)d->idx);
        return;
    }
    case RT_GCK_DICT_ENT: {
        size_t ne = sz / sizeof(rt_dict_entry);
        const rt_dict_entry *es = (const rt_dict_entry *)ptr;
        for (size_t i = 0; i < ne; i++) {
            gc_mark_val_ctx(c, es[i].key);
            gc_mark_val_ctx(c, es[i].value);
        }
        return;
    }
    case RT_GCK_SET:
        gc_mark_word_ctx(c, (uintptr_t)((const rt_set *)ptr)->table);
        return;
    case RT_GCK_SET_ENT: {
        size_t ne = sz / sizeof(rt_set_entry);
        const rt_set_entry *es = (const rt_set_entry *)ptr;
        for (size_t i = 0; i < ne; i++) gc_mark_val_ctx(c, es[i].key);
        return;
    }
    case RT_GCK_NTAB: {
        const ntab *t = (const ntab *)ptr;
        gc_mark_word_ctx(c, (uintptr_t)t->ent);
        gc_mark_word_ctx(c, (uintptr_t)t->dict);
        return;
    }
    case RT_GCK_NTAB_ENT: {
        size_t ne = sz / sizeof(ntab_ent);
        const ntab_ent *es = (const ntab_ent *)ptr;
        for (size_t i = 0; i < ne; i++) {
            gc_mark_word_ctx(c, (uintptr_t)es[i].name);
            gc_mark_val_ctx(c, es[i].v);
        }
        return;
    }
    case RT_GCK_OBJ_PLAIN: {
        const rt_obj *o = (const rt_obj *)ptr;
        const rt_class *cls = o->cls;
        gc_mark_word_ctx(c, (uintptr_t)cls);
        gc_mark_word_ctx(c, (uintptr_t)o->extra);
        if (cls && (cls->ready & RT_CLS_GC_EXACT)) {
            uint32_t nv = (uint32_t)((cls->ready >> RT_CLS_GC_VALS_SHIFT) & RT_CLS_GC_VALS_MASK);
            if (nv == 0 && cls->nfields > 0) nv = (uint32_t)cls->nfields;
            const rt_val *vs = (const rt_val *)(o + 1);
            for (uint32_t i = 0; i < nv; i++) gc_mark_val_ctx(c, vs[i]);
            uint32_t np = (uint32_t)((cls->ready >> RT_CLS_GC_PTRS_SHIFT) & RT_CLS_GC_PTRS_MASK);
            if (np > 0) {
                const void *const *ps = (const void *const *)(vs + nv);
                for (uint32_t i = 0; i < np; i++) gc_mark_word_ctx(c, (uintptr_t)ps[i]);
            }
        }
        return;
    }
    case RT_GCK_FUNC: {
        const rt_func *f = (const rt_func *)ptr;
        gc_mark_word_ctx(c, (uintptr_t)f->name);
        gc_mark_word_ctx(c, (uintptr_t)f->defaults);
        gc_mark_word_ctx(c, (uintptr_t)f->pnames);
        gc_mark_val_ctx(c, f->env);
        gc_mark_word_ctx(c, (uintptr_t)f->sig);
        return;
    }
    case RT_GCK_BYTES: {
        const rt_bytes *b = (const rt_bytes *)ptr;
        gc_mark_word_ctx(c, (uintptr_t)b->p);
        gc_mark_word_ctx(c, (uintptr_t)b->owner);
        return;
    }
    case RT_GCK_PTRS: {
        size_t np = sz / sizeof(void *);
        const void *const *ps = (const void *const *)ptr;
        for (size_t i = 0; i < np; i++) gc_mark_word_ctx(c, (uintptr_t)ps[i]);
        return;
    }
    case RT_GCK_IMMUTABLE:
    default:
        gc_scan_range(ptr, sz);
        return;
    }
}

static void gc_scan_page_slots(const gc_scan_ctx *ctx, gc_page *p)
{
    size_t nwords = ((size_t)p->h.nslots + 63u) >> 6;
    size_t slot_sz = p->h.slot_size;
    const char *base = p->h.base;
    uint8_t uk = p->h.uniform_kind;
    if (uk < 16u) {
        for (size_t w = 0; w < nwords; w++) {
            uint64_t todo = p->h.bits[w].mark & ~p->h.u.sc.scanned[w];
            if (!todo) continue;
            p->h.u.sc.scanned[w] |= todo;
            size_t wbase = w << 6;
            while (todo) {
                unsigned b = gc_ctz64(todo);
                todo &= todo - 1u;
                gc_scan_obj_exact(ctx, base + (wbase + b) * slot_sz, slot_sz, uk);
            }
        }
        return;
    }
    for (size_t w = 0; w < nwords; w++) {
        uint64_t todo = p->h.bits[w].mark & ~p->h.u.sc.scanned[w];
        if (!todo) continue;
        p->h.u.sc.scanned[w] |= todo;
        size_t wbase = w << 6;
        while (todo) {
            unsigned b = gc_ctz64(todo);
            todo &= todo - 1u;
            size_t idx = wbase + b;
            gc_scan_obj_exact(ctx, base + idx * slot_sz, slot_sz, gc_get_slot_kind(p, idx));
        }
    }
}

static void gc_drain_marks(void)
{
    gc_scan_ctx ctx;
    gc_init_scan_ctx(&ctx);
    if (ctx.span == 0u) return;
    for (;;) {
        while (gc_pq_head != gc_pq_tail || gc_mstack_len > 0) {
            while (gc_pq_head != gc_pq_tail) {
                gc_page *p = gc_pq[gc_pq_head & gc_pq_mask];
                gc_pq_head++;
                p->h.on_queue = 0;
                gc_scan_page_slots(&ctx, p);
            }
            while (gc_mstack_len > 0) {
                gc_mark_item it = gc_mstack[--gc_mstack_len];
                gc_scan_obj_exact(&ctx, it.base, it.size, it.kind);
            }
        }
        if (!gc_pq_overflow && !gc_mark_overflow) break;
        gc_pq_overflow = 0;
        gc_mark_overflow = 0;
        for (gc_page *p = gc_all_pages; p; p = p->h.next_all) {
            if (p->h.atomic) continue;
            p->h.on_queue = 0;
            gc_scan_page_slots(&ctx, p);
        }
        for (size_t i = 0; i < gc_old_large_len; i++) {
            gc_large *l = gc_old_large_sorted[i];
            if (!l->h.wb.atomic && l->h.wb.mark) gc_scan_obj_exact(&ctx, (const char *)(l + 1), l->h.size, l->h.wb.kind);
        }
        for (gc_large *l = gc_young_large_list; l; l = l->h.next) {
            if (!l->h.wb.atomic && l->h.wb.mark) gc_scan_obj_exact(&ctx, (const char *)(l + 1), l->h.size, l->h.wb.kind);
        }
    }
}



static int gc_cmp_root(const void *a, const void *b)
{
    uintptr_t pa = (uintptr_t)((const gc_root_range *)a)->addr;
    uintptr_t pb = (uintptr_t)((const gc_root_range *)b)->addr;
    return pa < pb ? -1 : pa > pb ? 1 : 0;
}

static void gc_coalesce_roots(void)
{
    if (!gc_roots_dirty || gc_nroots <= 1) { gc_roots_dirty = 0; return; }
    qsort(gc_roots, gc_nroots, sizeof(gc_root_range), gc_cmp_root);
    size_t out = 0;
    for (size_t i = 0; i < gc_nroots; i++) {
        uintptr_t a = (uintptr_t)gc_roots[i].addr;
        size_t sz = gc_roots[i].size;
        if (out > 0 && ((a & 7u) == 0u)) {
            uintptr_t prev_a = (uintptr_t)gc_roots[out - 1].addr;
            size_t prev_sz = gc_roots[out - 1].size;
            if ((prev_a & 7u) == 0u && (prev_sz & 7u) == 0u && a <= prev_a + prev_sz) {
                uintptr_t end = a + sz;
                if (end > prev_a + prev_sz) gc_roots[out - 1].size = (size_t)(end - prev_a);
                continue;
            }
        }
        gc_roots[out++] = gc_roots[i];
    }
    gc_nroots = out;
    gc_roots_dirty = 0;
}

static void gc_scan_static_class(const gc_scan_ctx *ctx, const rt_class *c)
{
    gc_mark_word_ctx(ctx, (uintptr_t)c->name);
    gc_mark_word_ctx(ctx, (uintptr_t)c->extra);
    gc_mark_word_ctx(ctx, (uintptr_t)c->bases);
    gc_mark_word_ctx(ctx, (uintptr_t)c->mro);
    gc_mark_word_ctx(ctx, (uintptr_t)c->meta);
    gc_mark_word_ctx(ctx, (uintptr_t)c->qual);
    if (c->fields && c->nfields > 0) {
        gc_mark_word_ctx(ctx, (uintptr_t)c->fields);
        for (int32_t i = 0; i < c->nfields; i++) gc_mark_word_ctx(ctx, (uintptr_t)c->fields[i].id);
    }
    if (c->slots && c->nslots > 0) {
        gc_mark_word_ctx(ctx, (uintptr_t)c->slots);
        for (int32_t i = 0; i < c->nslots; i++) {
            gc_mark_val_ctx(ctx, c->slots[i].fn);
            gc_mark_word_ctx(ctx, (uintptr_t)c->slots[i].id);
        }
    }
    if (c->cattrs && c->ncattrs > 0) {
        gc_mark_word_ctx(ctx, (uintptr_t)c->cattrs);
        for (int32_t i = 0; i < c->ncattrs; i++) {
            gc_mark_val_ctx(ctx, c->cattrs[i].value);
            gc_mark_word_ctx(ctx, (uintptr_t)c->cattrs[i].id);
        }
    }
}

static inline void gc_scan_aic_one(const gc_scan_ctx *ctx, const rt_attr_ic *ic, uint64_t ep)
{
    uint32_t ep32 = (uint32_t)ep;
    for (int k = 0; k < 4; k++) {
        const rt_attr_ic_ent *e = &ic->e[k];
        if ((uint32_t)(e->ep_shape >> 32) != ep32) continue;
        gc_mark_word_ctx(ctx, (uintptr_t)e->cls);
        gc_mark_val_ctx(ctx, e->val);
    }
}

static inline void gc_scan_cic_one(const gc_scan_ctx *ctx, const rt_call_ic *ic, uint64_t ep)
{
    uint32_t ep32 = (uint32_t)ep;
    for (int k = 0; k < 4; k++) {
        const rt_call_ic_ent *e = &ic->e[k];
        if ((uint32_t)(e->ep_shape >> 32) != ep32) continue;
        gc_mark_word_ctx(ctx, (uintptr_t)e->cls);
        gc_mark_word_ctx(ctx, (uintptr_t)e->fn);
    }
}

static inline void gc_scan_sic_one(const gc_scan_ctx *ctx, const rt_setattr_ic *ic, uint64_t ep)
{
    uint32_t ep32 = (uint32_t)ep;
    for (int k = 0; k < 4; k++) {
        const rt_setattr_ic_ent *e = &ic->e[k];
        if ((uint32_t)(e->ep_shape >> 32) != ep32) continue;
        gc_mark_word_ctx(ctx, (uintptr_t)e->cls);
    }
}

static void gc_mark_runtime_roots(int is_major)
{
    if (gc_roots_dirty) gc_coalesce_roots();
    /* Always-scanned runtime roots (small dynamic runtime state & unbarriered roots) */
    for (size_t i = 0; i < gc_nroots; i++) {
        gc_scan_range(gc_roots[i].addr, gc_roots[i].size);
    }
    /* Dirty-tracked per-module static roots (globals, function records, default arrays) */
    if (is_major || gc_dirty_mod_overflow) {
        gc_dirty_mod_overflow = 0;
        gc_dirty_mod_roots_len = 0;
        for (size_t i = 0; i < gc_mod_roots_len; i++) {
            rt_gc_mod_roots *m = gc_mod_roots[i];
            if (m->dirty) m->dirty = 0;
            for (size_t j = 0; j < m->nents; j++) {
                gc_scan_range(m->ents[j].addr, m->ents[j].size);
            }
        }
    } else {
        for (size_t i = 0; i < gc_dirty_mod_roots_len; i++) {
            rt_gc_mod_roots *m = gc_dirty_mod_roots[i];
            m->dirty = 0;
            for (size_t j = 0; j < m->nents; j++) {
                gc_scan_range(m->ents[j].addr, m->ents[j].size);
            }
        }
        gc_dirty_mod_roots_len = 0;
    }
    gc_scan_ctx ctx;
    gc_init_scan_ctx(&ctx);
    /* Static rt_class descriptors (runtime builtins, native cores, exceptions, emitted classes) */
    if (ctx.span != 0u) {
        if (is_major || !gc_static_class_dirty_mode || gc_dirty_classes_overflow) {
            gc_dirty_classes_overflow = 0;
            gc_dirty_classes_len = 0;
            for (size_t i = 0; i < gc_nstatic_classes; i++) {
                rt_class *c = gc_static_classes[i];
                if (c->ready & RT_CLS_GC_DIRTY) c->ready &= ~RT_CLS_GC_DIRTY;
                gc_scan_static_class(&ctx, c);
            }
        } else {
            for (size_t i = 0; i < gc_dirty_classes_len; i++) {
                rt_class *c = gc_dirty_classes[i];
                c->ready &= ~RT_CLS_GC_DIRTY;
                gc_scan_static_class(&ctx, c);
            }
            gc_dirty_classes_len = 0;
        }
        /* Dirty-tracked & live-tracked per-callsite IC tables (never fault untouched BSS IC pages) */
        if (gc_ic_epoch_ptr) {
            uint64_t ep = *gc_ic_epoch_ptr;
            if (is_major || gc_dirty_aic_overflow) {
                gc_dirty_aic_overflow = 0;
                gc_dirty_aic_len = 0;
                if (!gc_live_aic_overflow) {
                    for (size_t i = 0; i < gc_live_aic_len; i++) {
                        rt_attr_ic *ic = gc_live_aic[i];
                        if (ic->e[0]._pad & 2u) ic->e[0]._pad &= (uint16_t)~2u;
                        gc_scan_aic_one(&ctx, ic, ep);
                    }
                } else {
                    for (size_t i = 0; i < gc_aic_len; i++) {
                        if (gc_aic_tab[i].e[0]._pad & 2u) gc_aic_tab[i].e[0]._pad &= (uint16_t)~2u;
                        gc_scan_aic_one(&ctx, &gc_aic_tab[i], ep);
                    }
                }
            } else {
                for (size_t i = 0; i < gc_dirty_aic_len; i++) {
                    rt_attr_ic *ic = gc_dirty_aic[i];
                    ic->e[0]._pad &= (uint16_t)~2u;
                    gc_scan_aic_one(&ctx, ic, ep);
                }
                gc_dirty_aic_len = 0;
            }
            if (is_major || gc_dirty_cic_overflow) {
                gc_dirty_cic_overflow = 0;
                gc_dirty_cic_len = 0;
                if (!gc_live_cic_overflow) {
                    for (size_t i = 0; i < gc_live_cic_len; i++) {
                        rt_call_ic *ic = gc_live_cic[i];
                        if (ic->e[0]._pad & 2u) ic->e[0]._pad &= ~2u;
                        gc_scan_cic_one(&ctx, ic, ep);
                    }
                } else {
                    for (size_t i = 0; i < gc_cic_len; i++) {
                        if (gc_cic_tab[i].e[0]._pad & 2u) gc_cic_tab[i].e[0]._pad &= ~2u;
                        gc_scan_cic_one(&ctx, &gc_cic_tab[i], ep);
                    }
                }
            } else {
                for (size_t i = 0; i < gc_dirty_cic_len; i++) {
                    rt_call_ic *ic = gc_dirty_cic[i];
                    ic->e[0]._pad &= ~2u;
                    gc_scan_cic_one(&ctx, ic, ep);
                }
                gc_dirty_cic_len = 0;
            }
            if (is_major || gc_dirty_sic_overflow) {
                gc_dirty_sic_overflow = 0;
                gc_dirty_sic_len = 0;
                if (!gc_live_sic_overflow) {
                    for (size_t i = 0; i < gc_live_sic_len; i++) {
                        rt_setattr_ic *ic = gc_live_sic[i];
                        if (ic->e[0]._pad & 2u) ic->e[0]._pad &= (uint16_t)~2u;
                        gc_scan_sic_one(&ctx, ic, ep);
                    }
                } else {
                    for (size_t i = 0; i < gc_sic_len; i++) {
                        if (gc_sic_tab[i].e[0]._pad & 2u) gc_sic_tab[i].e[0]._pad &= (uint16_t)~2u;
                        gc_scan_sic_one(&ctx, &gc_sic_tab[i], ep);
                    }
                }
            } else {
                for (size_t i = 0; i < gc_dirty_sic_len; i++) {
                    rt_setattr_ic *ic = gc_dirty_sic[i];
                    ic->e[0]._pad &= (uint16_t)~2u;
                    gc_scan_sic_one(&ctx, ic, ep);
                }
                gc_dirty_sic_len = 0;
            }
        }
    } else {
        for (size_t i = 0; i < gc_dirty_classes_len; i++) gc_dirty_classes[i]->ready &= ~RT_CLS_GC_DIRTY;
        gc_dirty_classes_len = 0;
        for (size_t i = 0; i < gc_dirty_aic_len; i++) gc_dirty_aic[i]->e[0]._pad &= (uint16_t)~2u;
        gc_dirty_aic_len = 0;
        for (size_t i = 0; i < gc_dirty_cic_len; i++) gc_dirty_cic[i]->e[0]._pad &= ~2u;
        gc_dirty_cic_len = 0;
        for (size_t i = 0; i < gc_dirty_sic_len; i++) gc_dirty_sic[i]->e[0]._pad &= (uint16_t)~2u;
        gc_dirty_sic_len = 0;
    }
    /* Optional runtime subsystem root callbacks (registered lazily on first use) */
    for (size_t i = 0; i < gc_nroot_hooks; i++) {
        gc_root_hooks[i]();
    }
    /* Pending finalizers currently queued to run */
    for (size_t i = gc_fin_qhead; i < gc_fin_qtail; i++) {
        gc_mark_ptr((uintptr_t)gc_fin_queue[i]);
    }
}

static void gc_sort_large(gc_large **arr, size_t n)
{
    if (n <= 1) return;
    size_t sp = 0;
    size_t slo[64], shi[64];
    slo[0] = 0;
    shi[0] = n;
    sp = 1;
    while (sp > 0) {
        sp--;
        size_t lo = slo[sp], hi = shi[sp];
        while (hi - lo > 16u) {
            size_t mid = lo + ((hi - lo) >> 1);
            uintptr_t a = (uintptr_t)arr[lo], b = (uintptr_t)arr[mid], c = (uintptr_t)arr[hi - 1u];
            if (a > b) { gc_large *t = arr[lo]; arr[lo] = arr[mid]; arr[mid] = t; uintptr_t u = a; a = b; b = u; }
            if (b > c) { gc_large *t = arr[mid]; arr[mid] = arr[hi - 1u]; arr[hi - 1u] = t; b = c; if (a > b) { t = arr[lo]; arr[lo] = arr[mid]; arr[mid] = t; b = a; } }
            uintptr_t pivot = b;
            size_t i = lo, j = hi - 1u;
            for (;;) {
                while ((uintptr_t)arr[i] < pivot) i++;
                while ((uintptr_t)arr[j] > pivot) j--;
                if (i >= j) break;
                gc_large *t = arr[i]; arr[i] = arr[j]; arr[j] = t;
                i++;
                j--;
            }
            size_t split = j + 1u;
            if (split - lo < hi - split) {
                if (sp < 64u) { slo[sp] = split; shi[sp] = hi; sp++; }
                hi = split;
            } else {
                if (sp < 64u) { slo[sp] = lo; shi[sp] = split; sp++; }
                lo = split;
            }
        }
        for (size_t i = lo + 1u; i < hi; i++) {
            gc_large *key = arr[i];
            uintptr_t kv = (uintptr_t)key;
            size_t j = i;
            while (j > lo && (uintptr_t)arr[j - 1u] > kv) {
                arr[j] = arr[j - 1u];
                j--;
            }
            arr[j] = key;
        }
    }
}

static int gc_merge_large_into_old(gc_large *const *src, size_t n)
{
    if (n == 0) return 1;
    size_t total = gc_old_large_len + n;
    if (total > gc_old_large_cap) {
        size_t nc = gc_old_large_cap ? gc_old_large_cap * 2 : 64;
        while (nc < total) nc *= 2;
        gc_large **ns = realloc(gc_old_large_sorted, nc * sizeof *ns);
        if (!ns) return 0;
        gc_old_large_sorted = ns;
        gc_old_large_cap = nc;
    }
    size_t i = gc_old_large_len;
    size_t j = n;
    size_t dst = total;
    while (i > 0 && j > 0) {
        if ((uintptr_t)gc_old_large_sorted[i - 1u] > (uintptr_t)src[j - 1u]) {
            gc_old_large_sorted[--dst] = gc_old_large_sorted[--i];
        } else {
            gc_old_large_sorted[--dst] = src[--j];
        }
    }
    while (j > 0) gc_old_large_sorted[--dst] = src[--j];
    gc_old_large_len = total;
    return 1;
}

static void gc_prepare_large_for_gc(int is_major)
{
    gc_young_large_len = 0;
    if (gc_nyoung_large > 0) {
        if (gc_nyoung_large > gc_young_large_cap) {
            size_t nc = gc_young_large_cap ? gc_young_large_cap * 2 : 64;
            while (nc < gc_nyoung_large) nc *= 2;
            gc_large **ny = realloc(gc_young_large, nc * sizeof *ny);
            if (ny) { gc_young_large = ny; gc_young_large_cap = nc; }
        }
        if (gc_nyoung_large <= gc_young_large_cap) {
            size_t k = 0;
            for (gc_large *l = gc_young_large_list; l; l = l->h.next) {
                gc_young_large[k++] = l;
            }
            gc_sort_large(gc_young_large, k);
            gc_young_large_len = k;
        }
    }
    if (is_major) {
        if (gc_young_large_len > 0 && gc_merge_large_into_old(gc_young_large, gc_young_large_len)) {
            gc_young_large_list = NULL;
            gc_nyoung_large = 0;
            gc_young_large_len = 0;
        }
        for (size_t i = 0; i < gc_old_large_len; i++) {
            gc_large *l = gc_old_large_sorted[i];
            l->h.wb.mark = 0;
            l->h.wb.on_rem = 0;
            RT_ATOMIC_STORE_RELAXED(&l->h.wb.wb_skip, ~0ULL);
        }
        for (gc_large *l = gc_young_large_list; l; l = l->h.next) {
            l->h.wb.mark = 0;
            l->h.wb.on_rem = 0;
            RT_ATOMIC_STORE_RELAXED(&l->h.wb.wb_skip, ~0ULL);
        }
    }
}

static void gc_flush_bins(void)
{
    gc_flush_mcache(&gc_main_mcache, 0);
    for (rt_thread_state *t = rt_threads_head; t; t = t->next) {
        if (t->gc_mcache && t->gc_mcache != &gc_main_mcache) {
            gc_flush_mcache((gc_mcache *)t->gc_mcache, 0);
        }
    }
}

static void gc_enqueue_finalizer(rt_obj *o)
{
    if (gc_fin_qhead == gc_fin_qtail) {
        gc_fin_qhead = 0;
        gc_fin_qtail = 0;
    } else if (gc_fin_qhead > 0 && gc_fin_qtail == gc_fin_qcap) {
        size_t n = gc_fin_qtail - gc_fin_qhead;
        memmove(gc_fin_queue, gc_fin_queue + gc_fin_qhead, n * sizeof(rt_obj *));
        gc_fin_qhead = 0;
        gc_fin_qtail = n;
    }
    if (gc_fin_qtail == gc_fin_qcap) {
        size_t nc = gc_fin_qcap ? gc_fin_qcap * 2 : 32;
        rt_obj **nq = realloc(gc_fin_queue, nc * sizeof *nq);
        if (!nq) return;
        gc_fin_queue = nq;
        gc_fin_qcap = nc;
    }
    gc_fin_queue[gc_fin_qtail++] = o;
}

static void gc_drain_finalizers(void)
{
    rt_thread_state *ts = rt_tls_get();
    if (ts->gc_in_finalizer) return;
    gc_lock();
    if (gc_in_finalizer || gc_fin_qhead >= gc_fin_qtail) { gc_unlock(); return; }
    gc_in_finalizer = 1;
    ts->gc_in_finalizer = 1;
    while (gc_fin_qhead < gc_fin_qtail) {
        rt_obj *o = gc_fin_queue[gc_fin_qhead++];
        gc_unlock();
        if (gc_fin_runner) gc_fin_runner(o);
        gc_lock();
    }
    gc_fin_qhead = 0;
    gc_fin_qtail = 0;
    gc_in_finalizer = 0;
    ts->gc_in_finalizer = 0;
    gc_unlock();
}

static void gc_scan_large_dirty_cards(const gc_scan_ctx *ctx, gc_large *l)
{
    uint64_t cards = RT_ATOMIC_LOAD_RELAXED(&l->h.wb.wb_skip);
    RT_ATOMIC_STORE_RELAXED(&l->h.wb.wb_skip, 0ULL);
    l->h.wb.on_rem = 0;
    if (!cards) return;
    const char *base = (const char *)(l + 1);
    size_t sz = l->h.size;
    uint8_t kind = l->h.wb.kind;
    size_t esize;
    switch (kind) {
    case RT_GCK_DICT_ENT: esize = sizeof(rt_dict_entry); break;
    case RT_GCK_VALS:     esize = sizeof(rt_val); break;
    case RT_GCK_SET_ENT:  esize = sizeof(rt_set_entry); break;
    case RT_GCK_NTAB_ENT: esize = sizeof(ntab_ent); break;
    case RT_GCK_PTRS:     esize = sizeof(void *); break;
    default:
        gc_scan_obj_exact(ctx, base, sz, kind);
        return;
    }
    size_t ne = sz / esize;
    if (ne == 0) return;
    size_t cshift = l->h.wb.cshift;
    size_t csize = (size_t)1 << cshift;
    size_t last_idx = SIZE_MAX;
    while (cards) {
        unsigned card = gc_ctz64(cards);
        cards &= cards - 1u;
        size_t card_lo = (size_t)card << cshift;
        if (card_lo >= sz) continue;
        size_t card_hi = card_lo + csize;
        if (card_hi > sz) card_hi = sz;
        size_t i_lo = card_lo / esize;
        size_t i_hi = (card_hi - 1u) / esize;
        if (i_hi >= ne) i_hi = ne - 1u;
        if (last_idx != SIZE_MAX && i_lo <= last_idx) i_lo = last_idx + 1u;
        if (i_lo > i_hi) continue;
        switch (kind) {
        case RT_GCK_DICT_ENT: {
            const rt_dict_entry *es = (const rt_dict_entry *)base;
            for (size_t i = i_lo; i <= i_hi; i++) {
                gc_mark_val_ctx(ctx, es[i].key);
                gc_mark_val_ctx(ctx, es[i].value);
            }
            break;
        }
        case RT_GCK_VALS: {
            const rt_val *vs = (const rt_val *)base;
            for (size_t i = i_lo; i <= i_hi; i++) gc_mark_val_ctx(ctx, vs[i]);
            break;
        }
        case RT_GCK_SET_ENT: {
            const rt_set_entry *es = (const rt_set_entry *)base;
            for (size_t i = i_lo; i <= i_hi; i++) gc_mark_val_ctx(ctx, es[i].key);
            break;
        }
        case RT_GCK_NTAB_ENT: {
            const ntab_ent *es = (const ntab_ent *)base;
            for (size_t i = i_lo; i <= i_hi; i++) {
                gc_mark_word_ctx(ctx, (uintptr_t)es[i].name);
                gc_mark_val_ctx(ctx, es[i].v);
            }
            break;
        }
        case RT_GCK_PTRS: {
            const void *const *ps = (const void *const *)base;
            for (size_t i = i_lo; i <= i_hi; i++) gc_mark_word_ctx(ctx, (uintptr_t)ps[i]);
            break;
        }
        default: break;
        }
        last_idx = i_hi;
    }
}

static void gc_scan_remembered(const gc_scan_ctx *ctx)
{
    /* 1. Dirty 256-byte cards on old exact/mixed pages */
    for (size_t i = 0; i < gc_rem_pages_len; i++) {
        gc_page *p = gc_rem_pages[i];
        uint64_t cards = p->h.dirty_cards;
        p->h.dirty_cards = 0;
        p->h.wb_skip = (p->h.pool == 0 && p->h.has_old) ? 0ULL : ~0ULL;
        p->h.on_rem = 0;
        if (p->h.pool != 0 || !cards || !p->h.has_old) continue;
        size_t slot_sz = p->h.slot_size;
        const char *base = p->h.base;
        uint8_t uk = p->h.uniform_kind;
        size_t last_scanned = SIZE_MAX;
        while (cards) {
            unsigned card = gc_ctz64(cards);
            cards &= cards - 1u;
            size_t card_lo = (size_t)card << 8;
            size_t card_hi = card_lo + 256u;
            if (card_hi <= GC_PAGE_BASE_OFF || card_lo >= p->h.end_off) continue;
            size_t eff_lo = card_lo > GC_PAGE_BASE_OFF ? card_lo : GC_PAGE_BASE_OFF;
            size_t eff_hi = card_hi < p->h.end_off ? card_hi : p->h.end_off;
            size_t s_lo = (size_t)(((uint64_t)((eff_lo - GC_PAGE_BASE_OFF) >> 3) * (uint64_t)p->h.inv_slot8) >> 24);
            size_t s_hi = (size_t)(((uint64_t)(((eff_hi - 1u) - GC_PAGE_BASE_OFF) >> 3) * (uint64_t)p->h.inv_slot8) >> 24);
            if (s_hi >= p->h.nslots) s_hi = p->h.nslots - 1u;
            if (last_scanned != SIZE_MAX && s_lo <= last_scanned) s_lo = last_scanned + 1u;
            for (size_t idx = s_lo; idx <= s_hi; idx++) {
                /* scanned[] holds the exact pre-minor OLD bitmap before gc_drain_marks runs */
                if (!((p->h.u.sc.scanned[idx >> 6] >> (idx & 63u)) & 1u)) continue;
                uint8_t k = uk < 16u ? uk : gc_get_slot_kind(p, idx);
                if (k == RT_GCK_CONSERVATIVE) continue; /* handled in step 2 below */
                gc_scan_obj_exact(ctx, base + idx * slot_sz, slot_sz, k);
            }
            last_scanned = s_hi;
        }
    }
    gc_rem_pages_len = 0;

    /* 2. Old unbarriered RT_GCK_CONSERVATIVE pages (Pool 2: 100% uniform conservative) */
    for (size_t i = 0; i < gc_cons_old_len; i++) {
        gc_page *p = gc_cons_old_pages[i];
        if (!p->h.has_cons_old) continue;
        size_t nwords = ((size_t)p->h.nslots + 63u) >> 6;
        size_t slot_sz = p->h.slot_size;
        const char *base = p->h.base;
        for (size_t w = 0; w < nwords; w++) {
            uint64_t old_m = p->h.u.sc.scanned[w];
            if (!old_m) continue;
            size_t wb = w << 6;
            while (old_m) {
                unsigned b = gc_ctz64(old_m);
                old_m &= old_m - 1u;
                gc_scan_range(base + (wb + b) * slot_sz, slot_sz);
            }
        }
    }

    /* 3. Old large scannable objects that have dirty cards or are conservative */
    if (gc_rem_large_overflow) {
        for (size_t i = 0; i < gc_old_large_len; i++) {
            gc_large *l = gc_old_large_sorted[i];
            if (l->h.wb.atomic || !l->h.wb.mark) continue;
            if (l->h.wb.kind == RT_GCK_CONSERVATIVE) {
                gc_scan_range((const char *)(l + 1), l->h.size);
            } else if (RT_ATOMIC_LOAD_RELAXED(&l->h.wb.wb_skip)) {
                gc_scan_large_dirty_cards(ctx, l);
            }
        }
        gc_rem_large_overflow = 0;
    } else {
        for (size_t i = 0; i < gc_rem_large_len; i++) {
            gc_large *l = gc_rem_large[i];
            if (l->h.wb.mark && !l->h.wb.atomic && l->h.wb.kind != RT_GCK_CONSERVATIVE &&
                RT_ATOMIC_LOAD_RELAXED(&l->h.wb.wb_skip)) {
                gc_scan_large_dirty_cards(ctx, l);
            } else {
                l->h.wb.on_rem = 0;
            }
        }
        for (size_t i = 0; i < gc_cons_large_len; i++) {
            gc_large *l = gc_cons_large[i];
            if (l->h.wb.mark && !l->h.wb.atomic) {
                gc_scan_range((const char *)(l + 1), l->h.size);
            }
        }
    }
    gc_rem_large_len = 0;
}

