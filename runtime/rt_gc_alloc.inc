/* canopy runtime: 16 KiB BiBOP 3-pool generational allocator, page directory, write barriers, and root registration.
 * Plain ISO C11, zero external libraries. Included by runtime/rt_gc.c before rt_gc_mark.inc and rt_gc_sweep.inc.
 *
 * Layout:
 *   - Small objects (<= 2048 bytes): 26 segregated size classes (8-byte atomic-only class 0 + 16-byte-aligned
 *     classes 1..25 up to 2048 bytes) in aligned 16 KiB BiBOP pages (GC_PAGE_TOTAL = 16384), split into 3 pools:
 *       * Pool 0 (exact scannable): per-slot 4-bit RT_GCK_* kind tags + 256-byte dirty cards for generational WB.
 *       * Pool 1 (atomic / pointer-free): zero interior pointer scanning, uses extended hi_bits for 8-byte slots.
 *       * Pool 2 (conservative scannable): conservative word-by-word pointer scanning for untyped allocations.
 *     Allocation pops a per-page free list or bumps a per-page pointer with zero bitmap updates on the fast path.
 *     Interior pointers are resolved in O(1) via a 16 KiB-aligned flat page bitmap (covering up to 2 GB VA span)
 *     with fallback to an open-addressed page directory keyed by (addr >> 14).
 *   - Large objects (> 2048 bytes): malloc/calloc blocks with a 32-byte header (16-byte aligned payload), with
 *     medium-large totals (<= 256 KB) rounded to exact powers of two so OS malloc reuses freed blocks cleanly;
 *     tracked in a linked list and binary-searched by sorted payload address during marking and write barriers.
 *   - Generational collection: minor collections scan only young/dirty pages and remembered old cards/pages;
 *     major collections trace the full heap after GC_MAX_MINORS minors or when live bytes exceed gc_major_threshold.
 *   - Roots: C stack + registers (spilled with setjmp and scanned through a volatile function pointer so -O2
 *     cannot inline or omit the scan), emitted module globals/functions/classes registered via rt_gc_add_root,
 *     and runtime root hooks (including initialized static rt_class descriptors and slot/cattr tables).
 *   - Weak caches & finalizers: weak hooks clear unmarked cache entries before sweep; unreachable instances whose
 *     class defines __del__ are rescued once, removed from the finalizer registry, and invoked post-sweep.
 */

#define GC_PAGE_SHIFT 14
#define GC_PAGE_TOTAL ((size_t)1 << GC_PAGE_SHIFT)
#define GC_PAGE_WORDS 32u /* up to 2048 slots of 8 bytes in a 16 KB page */
#define GC_SMALL_MAX 2048u
#define GC_NCLASSES 26
#define GC_MIN_THRESHOLD ((size_t)2 << 20)
#define GC_MINOR_MIN_THRESHOLD ((size_t)4 << 20)
#define GC_MINOR_MAX_THRESHOLD ((size_t)12 << 20)
#define GC_MAJOR_MIN_THRESHOLD ((size_t)8 << 20)
#define GC_MAX_MINORS 32u
#define GC_FLAT_MAX_PAGES ((size_t)1 << 17) /* 2 GB VA span -> 16 KB flat page bitmap */
#define GC_FREE_PAGES_MAX 32u               /* bounded 512 KB empty-page recycle cache */

static const uint16_t gc_class_size[GC_NCLASSES] = {
    8,                                  /* 0: atomic-only 8-byte class */
    16, 32, 48, 64, 80, 96, 112, 128,   /* 1..8 (128 fits 5-entry rt_dict_entry[5] = 120 B) */
    160, 192, 208, 224, 256,            /* 9..13 (256 fits 10-entry rt_dict_entry[10] = 240 B) */
    320, 384, 448, 512,                 /* 14..17 */
    640, 768, 896, 1024,                /* 18..21 */
    1280, 1536, 1792, 2048              /* 22..25 */
};

/* Maps ((n - 1) >> 4) for 1 <= n <= 2048 to a 16-byte-aligned size class in 1..25. */
static const uint8_t gc_size_map[128] = {
     1,  2,  3,  4,  5,  6,  7,  8,   /* 1..128 */
     9,  9, 10, 10, 11, 12, 13, 13,   /* 129..256 */
    14, 14, 14, 14, 15, 15, 15, 15,   /* 257..384 */
    16, 16, 16, 16, 17, 17, 17, 17,   /* 385..512 */
    18, 18, 18, 18, 18, 18, 18, 18,   /* 513..640 */
    19, 19, 19, 19, 19, 19, 19, 19,   /* 641..768 */
    20, 20, 20, 20, 20, 20, 20, 20,   /* 769..896 */
    21, 21, 21, 21, 21, 21, 21, 21,   /* 897..1024 */
    22, 22, 22, 22, 22, 22, 22, 22,   /* 1025..1152 */
    22, 22, 22, 22, 22, 22, 22, 22,   /* 1153..1280 */
    23, 23, 23, 23, 23, 23, 23, 23,   /* 1281..1408 */
    23, 23, 23, 23, 23, 23, 23, 23,   /* 1409..1536 */
    24, 24, 24, 24, 24, 24, 24, 24,   /* 1537..1664 */
    24, 24, 24, 24, 24, 24, 24, 24,   /* 1665..1792 */
    25, 25, 25, 25, 25, 25, 25, 25,   /* 1793..1920 */
    25, 25, 25, 25, 25, 25, 25, 25    /* 1921..2048 */
};

static inline size_t gc_size_class(size_t n, int atomic)
{
    if (atomic && n <= 8u) return 0u;
    return n ? gc_size_map[(n - 1u) >> 4] : 1u;
}

typedef struct gc_page gc_page;

typedef struct {
    uint64_t alloc;
    uint64_t mark;
} gc_bit_pair;

typedef struct {
    rt_atomic_u64 wb_skip; /* offset 0: ~0ULL on young/non-P0 pages, dirty_cards on old P0 pages (checked inline by rt_gc_wb) */
    uint64_t dirty_cards;
    uint32_t inv_slot8;
    uint16_t end_off;
    uint16_t slot_size;
    uint16_t nslots;
    uint16_t bump_used;
    uint16_t live_count;
    uint8_t cls_idx;
    uint8_t atomic;
    uint8_t on_queue;
    uint8_t uniform_kind;
    uint8_t has_old;
    uint8_t on_rem;
    uint8_t alloc_dirty;
    uint8_t has_cons_old;
    uint8_t pool;          /* 0 = exact scannable, 1 = atomic, 2 = conservative scannable */
    uint8_t _pad;
    char *base;
    char *end;
    gc_page *next_all;
    gc_page *next_avail;
    gc_bit_pair bits[16];
    union {
        gc_bit_pair hi_bits[16];
        struct {
            uint64_t scanned[16];
            uint8_t kinds[496];
        } sc;
    } u;
} gc_page_hdr;

struct gc_page {
    gc_page_hdr h;
    char raw[GC_PAGE_TOTAL - sizeof(gc_page_hdr)];
};

#define GC_PAGE_BASE_OFF ((offsetof(gc_page, raw) + 15u) & ~(size_t)15u)

static inline gc_bit_pair *gc_page_bp(gc_page *p, size_t w)
{
    return w < 16u ? &p->h.bits[w] : &p->h.u.hi_bits[w - 16u];
}

typedef struct {
    char *bump_cur;
    char *bump_end;
    gc_page *cur_page;
    uint64_t free_word;
    uint64_t pure_cards;
    uint16_t slot_size;
    uint16_t word_base;
    uint16_t next_word;
    uint16_t nwords;
    uint16_t bump_idx;
    uint16_t bump_start;
    uint16_t _pad[2];
} gc_bin;

typedef union gc_large {
    struct {
        union gc_large *next;
        size_t size;
        rt_gc_large_wb wb;
    } h;
    max_align_t align;
    char pad[32];
} gc_large;
_Static_assert(sizeof(gc_large) == 32, "gc_large must be 32 bytes");
_Static_assert(offsetof(gc_large, h.wb) + sizeof(rt_gc_large_wb) == sizeof(gc_large), "rt_gc_large_wb must sit directly before payload");

typedef struct {
    uintptr_t key;   /* (addr >> GC_PAGE_SHIFT) + 1, or 0 for empty */
    gc_page *p;
} gc_pdir_ent;

typedef struct {
    const char *base;
    size_t size;
    uint8_t kind;
} gc_mark_item;

typedef struct {
    const void *addr;
    size_t size;
} gc_root_range;

#define GC_NPOOLS 3
typedef struct gc_mcache {
    gc_bin bins[GC_NPOOLS][GC_NCLASSES];
} gc_mcache;

static gc_mcache gc_main_mcache;

static inline gc_mcache *gc_cur_mcache(void)
{
    if (!rt_mt_is_active()) return &gc_main_mcache;
    rt_thread_state *ts = rt_tls_cur();
    if (!ts || !ts->gc_mcache) return &gc_main_mcache;
    return (gc_mcache *)ts->gc_mcache;
}

#if defined(__unix__) || defined(__APPLE__)
static pthread_mutex_t gc_alloc_mu = PTHREAD_MUTEX_INITIALIZER;
static inline void gc_lock(void)   { if (rt_mt_is_active()) pthread_mutex_lock(&gc_alloc_mu); }
static inline void gc_unlock(void) { if (rt_mt_is_active()) pthread_mutex_unlock(&gc_alloc_mu); }
#else
static inline void gc_lock(void) {}
static inline void gc_unlock(void) {}
#endif

static gc_page *gc_avail[GC_NPOOLS][GC_NCLASSES];
static gc_page *gc_all_pages;
static size_t gc_npages;

static gc_pdir_ent *gc_pdir;
static size_t gc_pdir_mask;
static size_t gc_pdir_used;
static rt_atomic_u64 *gc_flat_bits;
static rt_atomic_u64 *gc_minor_fbits;
static uint64_t *gc_old_p0_fbits;
static const rt_atomic_u64 *gc_mark_fbits;
static gc_page *gc_free_pages[GC_FREE_PAGES_MAX];
static size_t gc_free_pages_len;
static size_t gc_flat_words;
static uintptr_t gc_flat_base;
static uintptr_t gc_flat_span;
static int gc_flat_complete;
static int gc_flat_need_rebuild = 1;
static gc_page **gc_dirty_pages;
static size_t gc_dirty_pages_len;
static size_t gc_dirty_pages_cap;
static int gc_dirty_overflow;

static gc_large *gc_young_large_list;
static size_t gc_nyoung_large;
static size_t gc_nlarge;
static gc_large **gc_old_large_sorted;
static size_t gc_old_large_len;
static size_t gc_old_large_cap;
static size_t gc_old_large_bytes;
static uintptr_t gc_old_lmin = UINTPTR_MAX;
static uintptr_t gc_old_lmax = 0;
static uintptr_t gc_old_any_lmin = UINTPTR_MAX;
static uintptr_t gc_old_any_lmax = 0;
static uint64_t gc_old_lbits[64];
static gc_large **gc_young_large;
static size_t gc_young_large_len;
static size_t gc_young_large_cap;
static gc_large **gc_mark_large_arr;
static size_t gc_mark_large_len;
static uintptr_t gc_large_min = UINTPTR_MAX;
static uintptr_t gc_large_max = 0;

static uintptr_t gc_min_addr = UINTPTR_MAX;
static uintptr_t gc_max_addr = 0;
static uintptr_t gc_mark_min = UINTPTR_MAX;
static uintptr_t gc_mark_max = 0;
static uintptr_t gc_mark_lmin = UINTPTR_MAX;
static uintptr_t gc_mark_lmax = 0;

static size_t gc_live_bytes;
static rt_atomic_size gc_alloc_since_gc;
static size_t gc_threshold = GC_MIN_THRESHOLD;
static size_t gc_major_threshold = GC_MAJOR_MIN_THRESHOLD;
static unsigned gc_minor_count;
rt_gc_wb_cfg rt_gc_wb_st;
static int rt_gc_gen_active;
static int gc_collecting;
static int gc_in_finalizer;
static rt_atomic_int gc_imm_depth;
static int gc_imm_dirty;

static gc_mark_item *gc_mstack;
static size_t gc_mstack_len;
static size_t gc_mstack_cap;
static int gc_mark_overflow;
static gc_page **gc_pq;
static size_t gc_pq_head;
static size_t gc_pq_tail;
static size_t gc_pq_mask;
static int gc_pq_overflow;
static gc_page **gc_rem_pages;
static size_t gc_rem_pages_len;
static size_t gc_rem_pages_cap;
static gc_page **gc_cons_old_pages;
static size_t gc_cons_old_len;
static size_t gc_cons_old_cap;
static gc_large **gc_rem_large;
static size_t gc_rem_large_len;
static size_t gc_rem_large_cap;
static int gc_rem_large_overflow;
static gc_large **gc_cons_large;
static size_t gc_cons_large_len;
static size_t gc_cons_large_cap;

static gc_root_range *gc_roots;
static size_t gc_nroots;
static size_t gc_roots_cap;
static int gc_roots_dirty;

static rt_class **gc_static_classes;
static size_t gc_nstatic_classes;
static size_t gc_static_classes_cap;
static rt_class **gc_dirty_classes;
static size_t gc_dirty_classes_len;
static size_t gc_dirty_classes_cap;
static int gc_dirty_classes_overflow;
static int gc_static_class_dirty_mode;

static rt_gc_mod_roots **gc_mod_roots;
static size_t gc_mod_roots_len;
static size_t gc_mod_roots_cap;
static rt_gc_mod_roots **gc_dirty_mod_roots;
static size_t gc_dirty_mod_roots_len;
static size_t gc_dirty_mod_roots_cap;
static int gc_dirty_mod_overflow;

static rt_attr_ic *gc_aic_tab;
static size_t gc_aic_len;
static rt_call_ic *gc_cic_tab;
static size_t gc_cic_len;
static rt_setattr_ic *gc_sic_tab;
static size_t gc_sic_len;
static const uint64_t *gc_ic_epoch_ptr;
static rt_attr_ic **gc_dirty_aic;
static size_t gc_dirty_aic_len;
static size_t gc_dirty_aic_cap;
static int gc_dirty_aic_overflow;
static rt_attr_ic **gc_live_aic;
static size_t gc_live_aic_len;
static size_t gc_live_aic_cap;
static int gc_live_aic_overflow;
static rt_call_ic **gc_dirty_cic;
static size_t gc_dirty_cic_len;
static size_t gc_dirty_cic_cap;
static int gc_dirty_cic_overflow;
static rt_call_ic **gc_live_cic;
static size_t gc_live_cic_len;
static size_t gc_live_cic_cap;
static int gc_live_cic_overflow;
static rt_setattr_ic **gc_dirty_sic;
static size_t gc_dirty_sic_len;
static size_t gc_dirty_sic_cap;
static int gc_dirty_sic_overflow;
static rt_setattr_ic **gc_live_sic;
static size_t gc_live_sic_len;
static size_t gc_live_sic_cap;
static int gc_live_sic_overflow;

static rt_obj **gc_fin_list;
static size_t gc_nfin;
static size_t gc_fin_cap;

static rt_obj **gc_fin_queue;
static size_t gc_fin_qhead;
static size_t gc_fin_qtail;
static size_t gc_fin_qcap;

/* ---------- bit helpers (plain ISO C11) ---------- */

static size_t gc_popcount64(uint64_t x)
{
    x = x - ((x >> 1) & 0x5555555555555555ULL);
    x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
    x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return (size_t)((x * 0x0101010101010101ULL) >> 56);
}

static unsigned gc_ctz64(uint64_t x)
{
    static const unsigned char debruijn[64] = {
         0,  1, 48,  2, 57, 49, 28,  3, 61, 58, 50, 42, 38, 29, 17,  4,
        62, 55, 59, 36, 53, 51, 43, 22, 45, 39, 33, 30, 24, 18, 12,  5,
        63, 47, 56, 27, 60, 41, 37, 16, 54, 35, 52, 21, 44, 32, 23, 11,
        46, 26, 40, 15, 34, 20, 31, 10, 25, 14, 19,  9, 13,  8,  7,  6
    };
    return debruijn[((uint64_t)(x & (0ULL - x)) * 0x03F79D71B4CB0A89ULL) >> 58];
}

static size_t gc_hash_uptr(uintptr_t k)
{
    uint64_t x = (uint64_t)k;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return (size_t)x;
}

/* ---------- page directory ---------- */

static void gc_pdir_insert_raw(gc_pdir_ent *tab, size_t mask, uintptr_t key, gc_page *p, size_t *used)
{
    size_t i = gc_hash_uptr(key) & mask;
    for (;;) {
        gc_pdir_ent *e = &tab[i];
        if (e->key == 0) {
            e->key = key;
            e->p = p;
            (*used)++;
            return;
        }
        if (e->key == key) {
            e->p = p;
            return;
        }
        i = (i + 1) & mask;
    }
}

static void gc_pdir_rebuild(size_t min_cap)
{
    size_t need = gc_npages * 2 + 16;
    if (need < min_cap) need = min_cap;
    size_t cap = 64;
    while (cap < need) cap <<= 1;
    gc_pdir_ent *nt = calloc(cap, sizeof *nt);
    if (!nt) return;
    size_t mask = cap - 1, used = 0;
    for (gc_page *p = gc_all_pages; p; p = p->h.next_all) {
        uintptr_t k0 = ((uintptr_t)p >> GC_PAGE_SHIFT) + 1u;
        gc_pdir_insert_raw(nt, mask, k0, p, &used);
    }
    free(gc_pdir);
    gc_pdir = nt;
    gc_pdir_mask = mask;
    gc_pdir_used = used;
}

static void gc_pdir_register(gc_page *p)
{
    if (!gc_pdir || (gc_pdir_used + 2) * 2 > gc_pdir_mask + 1) {
        gc_pdir_rebuild(gc_pdir ? (gc_pdir_mask + 1) * 2 : 64);
        if (gc_pdir) return;
        rt_fail("MemoryError", "");
    }
    uintptr_t k0 = ((uintptr_t)p >> GC_PAGE_SHIFT) + 1u;
    gc_pdir_insert_raw(gc_pdir, gc_pdir_mask, k0, p, &gc_pdir_used);
}

static void gc_prepare_flat_map(void)
{
    if (!gc_all_pages) {
        gc_flat_base = 0;
        gc_flat_span = 0;
        gc_flat_complete = 1;
        return;
    }
    uintptr_t pmin = UINTPTR_MAX, pmax = 0;
    for (gc_page *p = gc_all_pages; p; p = p->h.next_all) {
        uintptr_t a = (uintptr_t)p;
        if (a < pmin) pmin = a;
        if (a > pmax) pmax = a;
    }
    size_t npg = (size_t)((pmax - pmin) >> GC_PAGE_SHIFT) + 1u;
    if (npg <= GC_FLAT_MAX_PAGES) {
        size_t words = (npg + 63u) >> 6;
        if (words > gc_flat_words) {
            rt_atomic_u64 *nb = realloc(gc_flat_bits, words * sizeof(rt_atomic_u64));
            rt_atomic_u64 *mb = realloc(gc_minor_fbits, words * sizeof(rt_atomic_u64));
            uint64_t *ob = realloc(gc_old_p0_fbits, words * sizeof(uint64_t));
            if (nb) gc_flat_bits = nb;
            if (mb) gc_minor_fbits = mb;
            if (ob) gc_old_p0_fbits = ob;
            if (!nb || !mb || !ob) {
                gc_flat_span = 0;
                gc_flat_complete = 0;
                gc_pdir_rebuild(64);
                return;
            }
            gc_flat_words = words;
        }
        for (size_t i = 0; i < words; i++) RT_ATOMIC_STORE_RELAXED(&gc_flat_bits[i], 0ULL);
        memset(gc_old_p0_fbits, 0, words * sizeof(uint64_t));
        for (gc_page *p = gc_all_pages; p; p = p->h.next_all) {
            size_t pg = (size_t)(((uintptr_t)p - pmin) >> GC_PAGE_SHIFT);
            RT_ATOMIC_OR_RELAXED(&gc_flat_bits[pg >> 6], (uint64_t)1 << (pg & 63u));
        }
        gc_flat_base = pmin;
        gc_flat_span = npg << GC_PAGE_SHIFT;
        gc_flat_complete = 1;
        return;
    }
    gc_flat_span = 0;
    gc_flat_complete = 0;
    gc_pdir_rebuild(64);
}

typedef void (*gc_hook_fn)(void);
#define GC_MAX_HOOKS 32
static gc_hook_fn gc_root_hooks[GC_MAX_HOOKS];
static size_t gc_nroot_hooks;
static gc_hook_fn gc_sweep_hooks[GC_MAX_HOOKS];
static size_t gc_nsweep_hooks;
static void (*gc_fin_runner)(rt_obj *o);
static void (*gc_weakref_drain)(void);
static int gc_cur_is_major;

/* ---------- root & class registration ---------- */

void rt_gc_add_root_hook(void (*fn)(void))
{
    if (!fn) return;
    gc_lock();
    for (size_t i = 0; i < gc_nroot_hooks; i++) if (gc_root_hooks[i] == fn) { gc_unlock(); return; }
    if (gc_nroot_hooks < GC_MAX_HOOKS) gc_root_hooks[gc_nroot_hooks++] = fn;
    gc_unlock();
}

void rt_gc_add_sweep_hook(void (*fn)(void))
{
    if (!fn) return;
    gc_lock();
    for (size_t i = 0; i < gc_nsweep_hooks; i++) if (gc_sweep_hooks[i] == fn) { gc_unlock(); return; }
    if (gc_nsweep_hooks < GC_MAX_HOOKS) gc_sweep_hooks[gc_nsweep_hooks++] = fn;
    gc_unlock();
}

void rt_gc_set_finalizer_runner(void (*fn)(rt_obj *o))
{
    gc_fin_runner = fn;
}

void rt_gc_set_weakref_drain(void (*fn)(void))
{
    gc_weakref_drain = fn;
}

int rt_gc_in_major(void)
{
    return gc_cur_is_major;
}

static void gc_scan_range(const void *base, size_t size);
static void gc_mark_ptr(uintptr_t addr);
void rt_gc_scan_range(const void *base, size_t size) { gc_scan_range(base, size); }
void rt_gc_mark_ptr(uintptr_t addr) { gc_mark_ptr(addr); }

static void gc_rem_push_page(gc_page *p)
{
    if (p->h.on_rem) return;
    p->h.on_rem = 1;
    if (gc_rem_pages_len == gc_rem_pages_cap) {
        size_t nc = gc_rem_pages_cap ? gc_rem_pages_cap * 2 : 128;
        gc_page **nr = realloc(gc_rem_pages, nc * sizeof *nr);
        if (!nr) return;
        gc_rem_pages = nr;
        gc_rem_pages_cap = nc;
    }
    gc_rem_pages[gc_rem_pages_len++] = p;
}

static void gc_cons_old_push(gc_page *p)
{
    if (gc_cons_old_len == gc_cons_old_cap) {
        size_t nc = gc_cons_old_cap ? gc_cons_old_cap * 2 : 128;
        gc_page **nr = realloc(gc_cons_old_pages, nc * sizeof *nr);
        if (!nr) return;
        gc_cons_old_pages = nr;
        gc_cons_old_cap = nc;
    }
    gc_cons_old_pages[gc_cons_old_len++] = p;
}


static void gc_dirty_page_push(gc_page *p)
{
    if (p->h.alloc_dirty) return;
    p->h.alloc_dirty = 1;
    if (gc_dirty_overflow) return;
    if (gc_dirty_pages_len == gc_dirty_pages_cap) {
        size_t nc = gc_dirty_pages_cap ? gc_dirty_pages_cap * 2 : 256;
        gc_page **nr = realloc(gc_dirty_pages, nc * sizeof *nr);
        if (!nr) { gc_dirty_overflow = 1; return; }
        gc_dirty_pages = nr;
        gc_dirty_pages_cap = nc;
    }
    gc_dirty_pages[gc_dirty_pages_len++] = p;
}

static void gc_rem_large_push(gc_large *l)
{
    if (gc_rem_large_overflow) return;
    if (gc_rem_large_len == gc_rem_large_cap) {
        size_t nc = gc_rem_large_cap ? gc_rem_large_cap * 2 : 32;
        gc_large **nr = realloc(gc_rem_large, nc * sizeof *nr);
        if (!nr) { gc_rem_large_overflow = 1; return; }
        gc_rem_large = nr;
        gc_rem_large_cap = nc;
    }
    gc_rem_large[gc_rem_large_len++] = l;
}

static void gc_cons_large_push(gc_large *l)
{
    if (gc_cons_large_len == gc_cons_large_cap) {
        size_t nc = gc_cons_large_cap ? gc_cons_large_cap * 2 : 32;
        gc_large **nr = realloc(gc_cons_large, nc * sizeof *nr);
        if (!nr) return;
        gc_cons_large = nr;
        gc_cons_large_cap = nc;
    }
    gc_cons_large[gc_cons_large_len++] = l;
}

static inline void gc_old_lbits_add(uintptr_t base, size_t size)
{
    if (size == 0) return;
    uintptr_t p0 = base >> GC_PAGE_SHIFT;
    uintptr_t p1 = (base + size - 1u) >> GC_PAGE_SHIFT;
    if (p1 - p0 >= 4096u) {
        memset(gc_old_lbits, 0xFF, sizeof gc_old_lbits);
        return;
    }
    for (uintptr_t pg = p0; pg <= p1; pg++) {
        size_t bit = (size_t)(pg & 4095u);
        gc_old_lbits[bit >> 6] |= (uint64_t)1 << (bit & 63u);
    }
}

static inline void gc_wb_mark_large_obj(gc_large *l, uintptr_t addr, size_t nbytes)
{
    if (l->h.wb.atomic || !l->h.wb.mark || l->h.wb.kind == RT_GCK_CONSERVATIVE) return;
    uintptr_t base = (uintptr_t)(l + 1);
    if (addr < base || addr >= base + l->h.size) return;
    size_t off0 = (size_t)(addr - base);
    size_t off1 = off0 + (nbytes > 0 ? nbytes - 1u : 0u);
    if (off1 >= l->h.size) off1 = l->h.size - 1u;
    unsigned c0 = (unsigned)(off0 >> l->h.wb.cshift);
    unsigned c1 = (unsigned)(off1 >> l->h.wb.cshift);
    if (c0 > 63u) c0 = 63u;
    if (c1 > 63u) c1 = 63u;
    uint64_t mask = (~0ULL >> (63u - (c1 - c0))) << c0;
    if ((RT_ATOMIC_LOAD_RELAXED(&l->h.wb.wb_skip) & mask) == mask) return;
    if (!l->h.wb.on_rem) {
        l->h.wb.on_rem = 1;
        gc_rem_large_push(l);
    }
    RT_ATOMIC_OR_RELAXED(&l->h.wb.wb_skip, mask);
}

static void gc_wb_mark_large(uintptr_t addr, size_t nbytes)
{
    if (gc_old_large_len == 0 || addr < gc_old_lmin || addr >= gc_old_lmax || !gc_old_large_sorted) return;
    size_t lo = 0, hi = gc_old_large_len;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        uintptr_t base = (uintptr_t)(gc_old_large_sorted[mid] + 1);
        if (base <= addr) lo = mid + 1;
        else hi = mid;
    }
    if (lo > 0) {
        gc_wb_mark_large_obj(gc_old_large_sorted[lo - 1], addr, nbytes);
    }
}

static inline int gc_card_has_old(const gc_page *p, unsigned card)
{
    size_t card_lo = (size_t)card << 8;
    size_t card_hi = card_lo + 256u;
    if (card_hi <= GC_PAGE_BASE_OFF || card_lo >= p->h.end_off) return 0;
    size_t eff_lo = card_lo > GC_PAGE_BASE_OFF ? card_lo : GC_PAGE_BASE_OFF;
    size_t eff_hi = card_hi < p->h.end_off ? card_hi : p->h.end_off;
    size_t s_lo = (size_t)(((uint64_t)((eff_lo - GC_PAGE_BASE_OFF) >> 3) * (uint64_t)p->h.inv_slot8) >> 24);
    size_t s_hi = (size_t)(((uint64_t)(((eff_hi - 1u) - GC_PAGE_BASE_OFF) >> 3) * (uint64_t)p->h.inv_slot8) >> 24);
    if (s_hi >= p->h.nslots) s_hi = p->h.nslots - 1u;
    size_t w0 = s_lo >> 6, w1 = s_hi >> 6;
    uint64_t m0 = ~0ULL << (s_lo & 63u);
    uint64_t m1 = ~0ULL >> (63u - (s_hi & 63u));
    if (w0 == w1) return (p->h.u.sc.scanned[w0] & (m0 & m1)) != 0;
    if (p->h.u.sc.scanned[w0] & m0) return 1;
    for (size_t w = w0 + 1u; w < w1; w++) if (p->h.u.sc.scanned[w]) return 1;
    return (p->h.u.sc.scanned[w1] & m1) != 0;
}

static inline void gc_wb_mark_page(gc_page *p, uintptr_t addr)
{
    size_t poff = (size_t)(addr & (GC_PAGE_TOTAL - 1u));
    if (poff < GC_PAGE_BASE_OFF || poff >= p->h.end_off) return;
    unsigned card = (unsigned)(poff >> 8);
    uint64_t bit = (uint64_t)1 << card;
    if (RT_ATOMIC_LOAD_RELAXED(&p->h.wb_skip) & bit) return;
    if (gc_card_has_old(p, card)) {
        p->h.dirty_cards |= bit;
        if (!p->h.on_rem) gc_rem_push_page(p);
    }
    RT_ATOMIC_OR_RELAXED(&p->h.wb_skip, bit);
}

static inline void gc_wb_mark_page_range(gc_page *p, uintptr_t addr, size_t nbytes)
{
    size_t poff = (size_t)(addr & (GC_PAGE_TOTAL - 1u));
    if (poff < GC_PAGE_BASE_OFF || poff >= p->h.end_off) return;
    size_t pend = poff + nbytes - 1u;
    if (pend >= p->h.end_off) pend = p->h.end_off - 1u;
    unsigned c0 = (unsigned)(poff >> 8);
    unsigned c1 = (unsigned)(pend >> 8);
    uint64_t cmask = (~0ULL >> (63u - (c1 - c0))) << c0;
    uint64_t todo = cmask & ~RT_ATOMIC_LOAD_RELAXED(&p->h.wb_skip);
    if (!todo) return;
    uint64_t dmask = 0;
    uint64_t rem = todo;
    while (rem) {
        unsigned card = gc_ctz64(rem);
        rem &= rem - 1u;
        if (gc_card_has_old(p, card)) dmask |= (uint64_t)1 << card;
    }
    if (dmask) {
        p->h.dirty_cards |= dmask;
        if (!p->h.on_rem) gc_rem_push_page(p);
    }
    RT_ATOMIC_OR_RELAXED(&p->h.wb_skip, todo);
}

void rt_gc_wb_small_slow(const void *ptr)
{
    if (gc_collecting) return;
    gc_lock();
    uintptr_t addr = (uintptr_t)ptr;
    gc_page *p = (gc_page *)(addr & ~(uintptr_t)(GC_PAGE_TOTAL - 1u));
    if (p->h.pool == 0 && p->h.has_old) gc_wb_mark_page(p, addr);
    gc_unlock();
}

void rt_gc_wb_large_slow(const void *base, const void *ptr, size_t nbytes)
{
    if (gc_collecting || !base || nbytes == 0) return;
    gc_lock();
    gc_large *l = ((gc_large *)base) - 1;
    gc_wb_mark_large_obj(l, (uintptr_t)ptr, nbytes);
    gc_unlock();
}

void rt_gc_wb_slow(const void *ptr)
{
    if (gc_collecting) return;
    gc_lock();
    uintptr_t addr = (uintptr_t)ptr;
    if (gc_flat_complete && gc_old_p0_fbits) {
        uintptr_t foff = addr - gc_flat_base;
        if (foff < gc_flat_span) {
            size_t pg = (size_t)(foff >> GC_PAGE_SHIFT);
            if ((gc_old_p0_fbits[pg >> 6] >> (pg & 63u)) & 1u) {
                gc_page *p = (gc_page *)(addr & ~(uintptr_t)(GC_PAGE_TOTAL - 1u));
                gc_wb_mark_page(p, addr);
                gc_unlock();
                return;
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
                    if (p->h.pool != 0 || !p->h.has_old) { gc_unlock(); return; }
                    gc_wb_mark_page(p, addr);
                    gc_unlock();
                    return;
                }
                break;
            }
            i = (i + 1) & gc_pdir_mask;
        }
    }
    gc_wb_mark_large(addr, 1u);
    gc_unlock();
}

void rt_gc_wb_range_slow(const void *ptr, size_t nbytes)
{
    if (gc_collecting || nbytes == 0) return;
    gc_lock();
    uintptr_t addr = (uintptr_t)ptr;
    if (gc_flat_complete && gc_old_p0_fbits) {
        uintptr_t foff = addr - gc_flat_base;
        if (foff < gc_flat_span) {
            size_t pg = (size_t)(foff >> GC_PAGE_SHIFT);
            if ((gc_old_p0_fbits[pg >> 6] >> (pg & 63u)) & 1u) {
                gc_page *p = (gc_page *)(addr & ~(uintptr_t)(GC_PAGE_TOTAL - 1u));
                gc_wb_mark_page_range(p, addr, nbytes);
                gc_unlock();
                return;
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
                    if (p->h.pool != 0 || !p->h.has_old) { gc_unlock(); return; }
                    gc_wb_mark_page_range(p, addr, nbytes);
                    gc_unlock();
                    return;
                }
                break;
            }
            i = (i + 1) & gc_pdir_mask;
        }
    }
    gc_wb_mark_large(addr, nbytes);
    gc_unlock();
}

void rt_gc_add_root(const void *addr, size_t size)
{
    if (!addr || size < sizeof(uintptr_t)) return;
    gc_lock();
    if (gc_nroots == gc_roots_cap) {
        size_t nc = gc_roots_cap ? gc_roots_cap * 2 : 64;
        gc_root_range *nr = realloc(gc_roots, nc * sizeof *nr);
        if (!nr) { gc_unlock(); rt_fail("MemoryError", ""); }
        gc_roots = nr;
        gc_roots_cap = nc;
    }
    gc_roots[gc_nroots].addr = addr;
    gc_roots[gc_nroots].size = size;
    gc_nroots++;
    gc_roots_dirty = 1;
    gc_unlock();
}

static int gc_addr_in_heap(uintptr_t addr)
{
    if (addr < gc_min_addr || addr >= gc_max_addr) return 0;
    if (gc_pdir) {
        uintptr_t key = (addr >> GC_PAGE_SHIFT) + 1u;
        size_t i = gc_hash_uptr(key) & gc_pdir_mask;
        for (;;) {
            gc_pdir_ent *e = &gc_pdir[i];
            if (e->key == 0) break;
            if (e->key == key) {
                if (e->p && addr >= (uintptr_t)e->p->h.base && addr < (uintptr_t)e->p->h.end) return 1;
                break;
            }
            i = (i + 1) & gc_pdir_mask;
        }
    }
    if (gc_nlarge > 0 && addr >= gc_large_min && addr < gc_large_max) {
        if (gc_old_large_len > 0 && gc_old_large_sorted) {
            size_t lo = 0, hi = gc_old_large_len;
            while (lo < hi) {
                size_t mid = lo + ((hi - lo) >> 1);
                uintptr_t base = (uintptr_t)(gc_old_large_sorted[mid] + 1);
                if (base <= addr) lo = mid + 1;
                else hi = mid;
            }
            if (lo > 0) {
                gc_large *l = gc_old_large_sorted[lo - 1];
                uintptr_t base = (uintptr_t)(l + 1);
                if (addr >= base && addr < base + l->h.size) return 1;
            }
        }
        for (gc_large *l = gc_young_large_list; l; l = l->h.next) {
            uintptr_t base = (uintptr_t)(l + 1);
            if (addr >= base && addr < base + l->h.size) return 1;
        }
    }
    return 0;
}

void rt_gc_imm_begin(void) { RT_ATOMIC_ADD_RELAXED(&gc_imm_depth, 1); }
void rt_gc_imm_end(void) { if (RT_ATOMIC_LOAD_RELAXED(&gc_imm_depth) > 0) RT_ATOMIC_ADD_RELAXED(&gc_imm_depth, -1); }
void rt_gc_enable_static_class_dirty_tracking(void) { gc_static_class_dirty_mode = 1; }

void rt_gc_wb_ntab_slot(const void *tp)
{
    gc_lock();
    int in_heap = gc_addr_in_heap((uintptr_t)tp);
    if (!in_heap) {
        rt_class *found = NULL;
        for (size_t i = 0; i < gc_nstatic_classes; i++) {
            if ((const void *)&gc_static_classes[i]->extra == tp) {
                found = gc_static_classes[i];
                break;
            }
        }
        gc_unlock();
        if (found) rt_gc_class_dirty_slow(found);
        return;
    }
    gc_unlock();
    if (in_heap) {
        rt_gc_wb(tp);
        return;
    }
}

void rt_gc_mod_dirty_slow(rt_gc_mod_roots *m)
{
    if (!m) return;
    gc_lock();
    if (m->dirty) { gc_unlock(); return; }
    m->dirty = 1;
    if (!m->registered || gc_dirty_mod_overflow) { gc_unlock(); return; }
    if (gc_dirty_mod_roots_len == gc_dirty_mod_roots_cap) {
        size_t nc = gc_dirty_mod_roots_cap ? gc_dirty_mod_roots_cap * 2 : 64;
        rt_gc_mod_roots **nr = realloc(gc_dirty_mod_roots, nc * sizeof *nr);
        if (!nr) { gc_dirty_mod_overflow = 1; gc_unlock(); return; }
        gc_dirty_mod_roots = nr;
        gc_dirty_mod_roots_cap = nc;
    }
    gc_dirty_mod_roots[gc_dirty_mod_roots_len++] = m;
    gc_unlock();
}

void rt_gc_register_mod_roots(rt_gc_mod_roots *m)
{
    if (!m) return;
    gc_lock();
    if (m->registered) { gc_unlock(); return; }
    if (gc_mod_roots_len == gc_mod_roots_cap) {
        size_t nc = gc_mod_roots_cap ? gc_mod_roots_cap * 2 : 64;
        rt_gc_mod_roots **nr = realloc(gc_mod_roots, nc * sizeof *nr);
        if (!nr) { gc_unlock(); rt_fail("MemoryError", ""); }
        gc_mod_roots = nr;
        gc_mod_roots_cap = nc;
    }
    gc_mod_roots[gc_mod_roots_len++] = m;
    m->registered = 1;
    m->dirty = 0;
    gc_unlock();
    rt_gc_mod_dirty_slow(m);
}

void rt_gc_class_dirty_slow(rt_class *c)
{
    if (!c) return;
    gc_lock();
    if (c->ready & RT_CLS_GC_DIRTY) { gc_unlock(); return; }
    c->ready |= RT_CLS_GC_DIRTY;
    if (gc_dirty_classes_overflow) { gc_unlock(); return; }
    if (gc_dirty_classes_len == gc_dirty_classes_cap) {
        size_t nc = gc_dirty_classes_cap ? gc_dirty_classes_cap * 2 : 64;
        rt_class **nr = realloc(gc_dirty_classes, nc * sizeof *nr);
        if (!nr) { gc_dirty_classes_overflow = 1; gc_unlock(); return; }
        gc_dirty_classes = nr;
        gc_dirty_classes_cap = nc;
    }
    gc_dirty_classes[gc_dirty_classes_len++] = c;
    gc_unlock();
}

void rt_gc_register_class(rt_class *c)
{
    if (!c) return;
    gc_lock();
    if ((c->ready & RT_CLS_GC_STATIC) || gc_addr_in_heap((uintptr_t)c)) { gc_unlock(); return; }
    if (gc_nstatic_classes == gc_static_classes_cap) {
        size_t nc = gc_static_classes_cap ? gc_static_classes_cap * 2 : 64;
        rt_class **nr = realloc(gc_static_classes, nc * sizeof *nr);
        if (!nr) { gc_unlock(); rt_fail("MemoryError", ""); }
        gc_static_classes = nr;
        gc_static_classes_cap = nc;
    }
    gc_static_classes[gc_nstatic_classes++] = c;
    c->ready |= RT_CLS_GC_STATIC;
    gc_unlock();
    rt_gc_class_dirty_slow(c);
}

void rt_gc_register_ic_tables(rt_attr_ic *aic, size_t naic, rt_call_ic *cic, size_t ncic, rt_setattr_ic *sic, size_t nsic, const uint64_t *epoch_ptr)
{
    gc_aic_tab = aic; gc_aic_len = naic;
    gc_cic_tab = cic; gc_cic_len = ncic;
    gc_sic_tab = sic; gc_sic_len = nsic;
    gc_ic_epoch_ptr = epoch_ptr;
}

void rt_gc_aic_dirty(rt_attr_ic *ic)
{
    if (!ic) return;
    gc_lock();
    if (!(ic->e[0]._pad & 1u) && !gc_live_aic_overflow) {
        if (gc_live_aic_len == gc_live_aic_cap) {
            size_t nc = gc_live_aic_cap ? gc_live_aic_cap * 2 : 64;
            rt_attr_ic **nr = realloc(gc_live_aic, nc * sizeof *nr);
            if (!nr) gc_live_aic_overflow = 1;
            else { gc_live_aic = nr; gc_live_aic_cap = nc; }
        }
        if (!gc_live_aic_overflow) {
            ic->e[0]._pad |= 1u;
            gc_live_aic[gc_live_aic_len++] = ic;
        }
    }
    if (!(ic->e[0]._pad & 2u) && !gc_dirty_aic_overflow) {
        if (gc_dirty_aic_len == gc_dirty_aic_cap) {
            size_t nc = gc_dirty_aic_cap ? gc_dirty_aic_cap * 2 : 64;
            rt_attr_ic **nr = realloc(gc_dirty_aic, nc * sizeof *nr);
            if (!nr) { gc_dirty_aic_overflow = 1; gc_unlock(); return; }
            gc_dirty_aic = nr;
            gc_dirty_aic_cap = nc;
        }
        ic->e[0]._pad |= 2u;
        gc_dirty_aic[gc_dirty_aic_len++] = ic;
    }
    gc_unlock();
}

void rt_gc_cic_dirty(rt_call_ic *ic)
{
    if (!ic) return;
    gc_lock();
    if (!(ic->e[0]._pad & 1u) && !gc_live_cic_overflow) {
        if (gc_live_cic_len == gc_live_cic_cap) {
            size_t nc = gc_live_cic_cap ? gc_live_cic_cap * 2 : 64;
            rt_call_ic **nr = realloc(gc_live_cic, nc * sizeof *nr);
            if (!nr) gc_live_cic_overflow = 1;
            else { gc_live_cic = nr; gc_live_cic_cap = nc; }
        }
        if (!gc_live_cic_overflow) {
            ic->e[0]._pad |= 1u;
            gc_live_cic[gc_live_cic_len++] = ic;
        }
    }
    if (!(ic->e[0]._pad & 2u) && !gc_dirty_cic_overflow) {
        if (gc_dirty_cic_len == gc_dirty_cic_cap) {
            size_t nc = gc_dirty_cic_cap ? gc_dirty_cic_cap * 2 : 64;
            rt_call_ic **nr = realloc(gc_dirty_cic, nc * sizeof *nr);
            if (!nr) { gc_dirty_cic_overflow = 1; gc_unlock(); return; }
            gc_dirty_cic = nr;
            gc_dirty_cic_cap = nc;
        }
        ic->e[0]._pad |= 2u;
        gc_dirty_cic[gc_dirty_cic_len++] = ic;
    }
    gc_unlock();
}

void rt_gc_sic_dirty(rt_setattr_ic *ic)
{
    if (!ic) return;
    gc_lock();
    if (!(ic->e[0]._pad & 1u) && !gc_live_sic_overflow) {
        if (gc_live_sic_len == gc_live_sic_cap) {
            size_t nc = gc_live_sic_cap ? gc_live_sic_cap * 2 : 64;
            rt_setattr_ic **nr = realloc(gc_live_sic, nc * sizeof *nr);
            if (!nr) gc_live_sic_overflow = 1;
            else { gc_live_sic = nr; gc_live_sic_cap = nc; }
        }
        if (!gc_live_sic_overflow) {
            ic->e[0]._pad |= 1u;
            gc_live_sic[gc_live_sic_len++] = ic;
        }
    }
    if (!(ic->e[0]._pad & 2u) && !gc_dirty_sic_overflow) {
        if (gc_dirty_sic_len == gc_dirty_sic_cap) {
            size_t nc = gc_dirty_sic_cap ? gc_dirty_sic_cap * 2 : 64;
            rt_setattr_ic **nr = realloc(gc_dirty_sic, nc * sizeof *nr);
            if (!nr) { gc_dirty_sic_overflow = 1; gc_unlock(); return; }
            gc_dirty_sic = nr;
            gc_dirty_sic_cap = nc;
        }
        ic->e[0]._pad |= 2u;
        gc_dirty_sic[gc_dirty_sic_len++] = ic;
    }
    gc_unlock();
}

void rt_gc_register_finalizer(rt_obj *o)
{
    if (!o) return;
    gc_lock();
    if (gc_nfin == gc_fin_cap) {
        size_t nc = gc_fin_cap ? gc_fin_cap * 2 : 32;
        rt_obj **nr = realloc(gc_fin_list, nc * sizeof *nr);
        if (!nr) { gc_unlock(); rt_fail("MemoryError", ""); }
        gc_fin_list = nr;
        gc_fin_cap = nc;
    }
    gc_fin_list[gc_nfin++] = o;
    gc_unlock();
}

void rt_gc_register_finalizer_unique(rt_obj *o)
{
    if (!o) return;
    gc_lock();
    for (size_t i = 0; i < gc_nfin; i++) if (gc_fin_list[i] == o) { gc_unlock(); return; }
    if (gc_nfin == gc_fin_cap) {
        size_t nc = gc_fin_cap ? gc_fin_cap * 2 : 32;
        rt_obj **nr = realloc(gc_fin_list, nc * sizeof *nr);
        if (!nr) { gc_unlock(); rt_fail("MemoryError", ""); }
        gc_fin_list = nr;
        gc_fin_cap = nc;
    }
    gc_fin_list[gc_nfin++] = o;
    gc_unlock();
}

void rt_gc_mark_subclasses_del(rt_class *base)
{
    for (size_t i = 0; i < gc_nstatic_classes; i++) {
        rt_class *c = gc_static_classes[i];
        if (!(c->ready & RT_CLS_HAS_DEL) && rt_class_is_subclass(c, base)) c->ready |= RT_CLS_HAS_DEL;
    }
    if (cls_created) {
        for (int64_t i = 0; i < cls_created->len; i++) {
            rt_val cv = rt_list_item(cls_created, i);
            if (rt_val_is_class(cv) && !(rt_val_class_ptr(cv)->ready & RT_CLS_HAS_DEL) && rt_class_is_subclass(rt_val_class_ptr(cv), base)) rt_val_class_ptr(cv)->ready |= RT_CLS_HAS_DEL;
        }
    }
}


static inline size_t gc_page_slot_idx(const gc_page *p, uintptr_t addr)
{
    size_t off = (size_t)(addr & (GC_PAGE_TOTAL - 1u)) - GC_PAGE_BASE_OFF;
    return (size_t)(((uint64_t)(off >> 3) * (uint64_t)p->h.inv_slot8) >> 24);
}

static inline uint8_t gc_get_slot_kind(const gc_page *p, size_t idx)
{
    uint8_t b = p->h.u.sc.kinds[idx >> 1];
    return (uint8_t)((idx & 1u) ? (b >> 4) : (b & 0x0Fu));
}

static inline void gc_set_slot_kind_idx(gc_page *p, size_t idx, uint8_t kind)
{
    unsigned shift = (unsigned)((idx & 1u) << 2);
    uint8_t *kp = &p->h.u.sc.kinds[idx >> 1];
    *kp = (uint8_t)((*kp & ~(0x0Fu << shift)) | ((unsigned)kind << shift));
    if (p->h.uniform_kind != kind) {
        if (p->h.uniform_kind == 0xFEu) p->h.uniform_kind = kind;
        else p->h.uniform_kind = 0xFFu;
    }
}

static inline void gc_set_alloc_range(gc_page *p, uint16_t lo, uint16_t hi)
{
    if (lo >= hi) return;
    size_t w0 = (size_t)lo >> 6, w1 = (size_t)(hi - 1u) >> 6;
    uint64_t m0 = ~0ULL << (lo & 63u);
    uint64_t m1 = ~0ULL >> (63u - ((hi - 1u) & 63u));
    if (w0 == w1) {
        gc_page_bp(p, w0)->alloc |= (m0 & m1);
        return;
    }
    gc_page_bp(p, w0)->alloc |= m0;
    for (size_t w = w0 + 1u; w < w1; w++) gc_page_bp(p, w)->alloc = ~0ULL;
    gc_page_bp(p, w1)->alloc |= m1;
}

static void gc_flush_mcache(gc_mcache *mc, int return_to_avail)
{
    if (!mc) return;
    for (int a = 0; a < GC_NPOOLS; a++) {
        for (int c = 0; c < GC_NCLASSES; c++) {
            gc_bin *b = &mc->bins[a][c];
            gc_page *p = b->cur_page;
            if (!p) continue;
            if (b->free_word) {
                gc_page_bp(p, b->word_base >> 6)->alloc &= ~b->free_word;
                b->free_word = 0;
            }
            if (b->bump_idx > b->bump_start) {
                gc_set_alloc_range(p, b->bump_start, b->bump_idx);
                if (b->bump_idx > p->h.bump_used) p->h.bump_used = b->bump_idx;
            }
            if (return_to_avail) {
                p->h.next_avail = gc_avail[a][c];
                gc_avail[a][c] = p;
            }
            b->pure_cards = 0;
            b->bump_cur = NULL;
            b->bump_end = NULL;
            b->cur_page = NULL;
            b->word_base = 0;
            b->next_word = 0;
            b->nwords = 0;
            b->bump_idx = 0;
            b->bump_start = 0;
        }
    }
}

void *rt_gc_mcache_alloc(void)
{
    gc_mcache *mc = (gc_mcache *)calloc(1, sizeof *mc);
    if (!mc) rt_fail("MemoryError", "");
    return mc;
}

void rt_gc_mcache_release(void *p)
{
    if (!p || p == &gc_main_mcache) return;
    gc_lock();
    gc_flush_mcache((gc_mcache *)p, 0);
    gc_unlock();
    free(p);
}

static void gc_trigger_collect(int scan_stack, int run_finalizers, int force_major);
static void rt_gc_shutdown(void);

/* ---------- allocation ---------- */

static inline int gc_bin_next_word(gc_bin *b)
{
    gc_page *p = b->cur_page;
    uint16_t lim = p->h.bump_used;
    while (b->next_word < b->nwords) {
        uint16_t w = b->next_word++;
        uint64_t mask = ((size_t)w * 64u + 64u <= lim)
            ? ~0ULL
            : (((uint64_t)1 << (lim & 63u)) - 1u);
        gc_bit_pair *bp = gc_page_bp(p, w);
        uint64_t fw = (~bp->alloc) & mask;
        if (fw) {
            bp->alloc |= fw;
            b->free_word = fw;
            b->word_base = (uint16_t)(w << 6);
            return 1;
        }
    }
    return 0;
}

static void gc_adopt_page(gc_page *p, gc_bin *b)
{
    b->cur_page = p;
    b->slot_size = p->h.slot_size;
    b->bump_cur = p->h.base + (size_t)p->h.bump_used * p->h.slot_size;
    b->bump_end = p->h.end;
    b->bump_idx = p->h.bump_used;
    b->bump_start = p->h.bump_used;
    b->free_word = 0;
    b->pure_cards = 0;
    b->word_base = 0;
    b->next_word = 0;
    b->nwords = (uint16_t)(((size_t)p->h.bump_used + 63u) >> 6);
    gc_dirty_page_push(p);
    RT_ATOMIC_ADD_RELAXED(&gc_alloc_since_gc, (size_t)(p->h.nslots - p->h.live_count) * p->h.slot_size);
}

/* Advance Pool-0 bin to its next contiguous run of pure-young (zero-old-object) 256-byte cards. */
static inline int gc_p0_next_run(gc_bin *b)
{
    gc_page *p = b->cur_page;
    size_t ssz = p->h.slot_size;
    uint64_t pc = b->pure_cards;
    while (pc) {
        unsigned c0 = gc_ctz64(pc);
        uint64_t shifted = pc >> c0;
        unsigned run_len = (~shifted) ? gc_ctz64(~shifted) : (64u - c0);
        uint64_t rmask = (run_len == 64u) ? ~0ULL : (((uint64_t)1 << run_len) - 1u);
        pc &= ~(rmask << c0);
        size_t run_lo = (size_t)c0 << 8;
        if (run_lo < GC_PAGE_BASE_OFF) run_lo = GC_PAGE_BASE_OFF;
        size_t run_hi = (size_t)(c0 + run_len) << 8;
        if (run_hi > p->h.end_off) run_hi = p->h.end_off;
        size_t s_lo = (run_lo <= GC_PAGE_BASE_OFF) ? 0u : gc_page_slot_idx(p, (uintptr_t)p + run_lo);
        while (s_lo < p->h.nslots && GC_PAGE_BASE_OFF + s_lo * ssz < run_lo) s_lo++;
        size_t s_end = (run_hi >= p->h.end_off) ? p->h.nslots : gc_page_slot_idx(p, (uintptr_t)p + run_hi);
        while (s_end > s_lo && GC_PAGE_BASE_OFF + s_end * ssz > run_hi) s_end--;
        if (s_end > p->h.nslots) s_end = p->h.nslots;
        if (s_lo < s_end) {
            b->pure_cards = pc;
            if (s_lo < p->h.bump_used) {
                size_t z_end = s_end < p->h.bump_used ? s_end : p->h.bump_used;
                memset(p->h.base + s_lo * ssz, 0, (z_end - s_lo) * ssz);
            }
            b->bump_cur = p->h.base + s_lo * ssz;
            b->bump_end = p->h.base + s_end * ssz;
            b->bump_start = (uint16_t)s_lo;
            b->bump_idx = (uint16_t)s_lo;
            RT_ATOMIC_ADD_RELAXED(&gc_alloc_since_gc, (s_end - s_lo) * ssz);
            return 1;
        }
    }
    b->pure_cards = 0;
    return 0;
}

static int gc_adopt_p0_page(gc_page *p, gc_bin *b)
{
    uint64_t oc = 0;
    size_t nwords = ((size_t)p->h.nslots + 63u) >> 6;
    size_t ssz = p->h.slot_size;
    for (size_t w = 0; w < nwords; w++) {
        uint64_t m = p->h.u.sc.scanned[w];
        if (!m) continue;
        size_t wb = w << 6;
        while (m) {
            unsigned bit = gc_ctz64(m);
            m &= m - 1u;
            size_t off0 = GC_PAGE_BASE_OFF + (wb + bit) * ssz;
            unsigned c0 = (unsigned)(off0 >> 8);
            unsigned c1 = (unsigned)((off0 + ssz - 1u) >> 8);
            oc |= (~0ULL >> (63u - (c1 - c0))) << c0;
        }
    }
    RT_ATOMIC_STORE_RELAXED(&p->h.wb_skip, p->h.dirty_cards | ~oc);
    unsigned c_first = (unsigned)(GC_PAGE_BASE_OFF >> 8);
    unsigned c_last = (unsigned)((p->h.end_off - 1u) >> 8);
    uint64_t valid = (~0ULL >> (63u - (c_last - c_first))) << c_first;
    uint64_t pure = (~oc) & valid;
    /* Use pure-young card bump runs whenever the page has >= 24 pure cards (6 KB+, ~40% of page);
     * otherwise fall back to word-at-a-time reuse (still setting wb_skip for all pure cards) so RAM stays compact. */
    if (pure && gc_popcount64(pure) >= 24u) {
        b->cur_page = p;
        b->slot_size = p->h.slot_size;
        b->free_word = 0;
        b->pure_cards = pure;
        b->bump_cur = NULL;
        b->bump_end = NULL;
        b->bump_start = 0;
        b->bump_idx = 0;
        b->word_base = 0;
        b->next_word = 0;
        b->nwords = 0;
        if (gc_p0_next_run(b)) {
            gc_dirty_page_push(p);
            return 1;
        }
    }
    gc_adopt_page(p, b);
    return 1;
}

static gc_page *gc_new_page(size_t cls_idx, int pool)
{
    int atomic = (pool == 1);
    gc_page *p = NULL;
    if (gc_free_pages_len > 0) {
        p = gc_free_pages[--gc_free_pages_len];
    } else {
        p = aligned_alloc(GC_PAGE_TOTAL, GC_PAGE_TOTAL);
        if (!p) {
            return NULL;
        }
    }
    if (atomic) memset(&p->h, 0, sizeof p->h);
    else memset(p, 0, sizeof *p);
    uint16_t slot_sz = gc_class_size[cls_idx];
    char *base = (char *)p + GC_PAGE_BASE_OFF;
    size_t avail = (size_t)((p->raw + sizeof p->raw) - base);
    uint16_t nslots = (uint16_t)(avail / slot_sz);
    uint32_t slot8 = (uint32_t)(slot_sz >> 3);
    RT_ATOMIC_STORE_RELAXED(&p->h.wb_skip, ~0ULL);
    p->h.base = base;
    p->h.end = base + (size_t)nslots * slot_sz;
    p->h.end_off = (uint16_t)(GC_PAGE_BASE_OFF + (size_t)nslots * slot_sz);
    p->h.slot_size = slot_sz;
    p->h.nslots = nslots;
    p->h.inv_slot8 = (uint32_t)((((uint64_t)1 << 24) + slot8 - 1u) / slot8);
    p->h.cls_idx = (uint8_t)cls_idx;
    p->h.atomic = (uint8_t)atomic;
    p->h.pool = (uint8_t)pool;
    p->h.uniform_kind = (pool == 2) ? RT_GCK_CONSERVATIVE : 0xFEu;
    gc_dirty_page_push(p);
    p->h.next_all = gc_all_pages;
    gc_all_pages = p;
    gc_npages++;
    if ((uintptr_t)p->h.base < gc_min_addr) gc_min_addr = (uintptr_t)p->h.base;
    if ((uintptr_t)p->h.end > gc_max_addr) gc_max_addr = (uintptr_t)p->h.end;
    if (gc_flat_complete) {
        uintptr_t foff = (uintptr_t)p - gc_flat_base;
        if (foff < gc_flat_span) {
            size_t pg = (size_t)(foff >> GC_PAGE_SHIFT);
            RT_ATOMIC_OR_RELAXED(&gc_flat_bits[pg >> 6], (uint64_t)1 << (pg & 63u));
        } else {
            gc_flat_need_rebuild = 1;
        }
    } else {
        gc_pdir_register(p);
    }
    return p;
}

static inline void gc_zero_slot(void *p, size_t c)
{
    uint64_t *q = (uint64_t *)p;
    switch (c) {
    case 1: q[0] = 0; q[1] = 0; return;
    case 2: q[0] = 0; q[1] = 0; q[2] = 0; q[3] = 0; return;
    case 3: q[0] = 0; q[1] = 0; q[2] = 0; q[3] = 0; q[4] = 0; q[5] = 0; return;
    case 4: q[0] = 0; q[1] = 0; q[2] = 0; q[3] = 0; q[4] = 0; q[5] = 0; q[6] = 0; q[7] = 0; return;
    default: memset(p, 0, gc_class_size[c]); return;
    }
}

static void *gc_refill(size_t cls_idx, int pool, int zero, uint8_t kind)
{
    if (!rt_gc_shutdown_hook) rt_gc_shutdown_hook = rt_gc_shutdown;
    gc_bin *b = &gc_cur_mcache()->bins[pool][cls_idx];
    for (;;) {
        if (b->cur_page) {
            gc_page *old = b->cur_page;
            if (b->bump_idx > b->bump_start) {
                gc_set_alloc_range(old, b->bump_start, b->bump_idx);
                if (b->bump_idx > old->h.bump_used) old->h.bump_used = b->bump_idx;
                b->bump_start = b->bump_idx;
            }
            if (pool == 0 && b->pure_cards && gc_p0_next_run(b)) {
                void *r = b->bump_cur;
                b->bump_cur += b->slot_size;
                gc_set_slot_kind_idx(old, b->bump_idx++, kind);
                return r;
            }
            if (b->next_word < b->nwords && gc_bin_next_word(b)) {
                uint64_t fw = b->free_word;
                unsigned bit = gc_ctz64(fw);
                b->free_word = fw & (fw - 1u);
                size_t idx = (size_t)b->word_base + bit;
                void *r = old->h.base + idx * b->slot_size;
                if (pool != 1) {
                    if (zero) gc_zero_slot(r, cls_idx);
                    if (pool == 0) gc_set_slot_kind_idx(old, idx, kind);
                }
                return r;
            }
            b->cur_page = NULL;
            b->bump_cur = NULL;
            b->bump_end = NULL;
            b->free_word = 0;
            b->pure_cards = 0;
            b->next_word = 0;
            b->nwords = 0;
            b->bump_idx = 0;
            b->bump_start = 0;
        }
        rt_gc_safepoint();
        if (!gc_collecting && rt_gc_stack_base && RT_ATOMIC_LOAD_RELAXED(&gc_alloc_since_gc) >= gc_threshold) {
            gc_trigger_collect(1, 1, 0);
        }
        gc_lock();
        gc_page *p = gc_avail[pool][cls_idx];
        if (p) {
            gc_avail[pool][cls_idx] = p->h.next_avail;
            p->h.next_avail = NULL;
            if (pool == 0) gc_adopt_p0_page(p, b);
            else gc_adopt_page(p, b);
            gc_unlock();
            if (b->bump_cur < b->bump_end) {
                void *r = b->bump_cur;
                b->bump_cur += b->slot_size;
                size_t idx = b->bump_idx++;
                if (pool == 0) gc_set_slot_kind_idx(p, idx, kind);
                return r;
            }
            continue;
        }
        p = gc_new_page(cls_idx, pool);
        gc_unlock();
        if (!p) {
            if (!gc_collecting && rt_gc_stack_base) {
                gc_trigger_collect(1, 1, 1);
                gc_lock();
                p = gc_new_page(cls_idx, pool);
                gc_unlock();
            }
            if (!p) rt_fail("MemoryError", "");
        }
        b->cur_page = p;
        b->slot_size = p->h.slot_size;
        b->bump_cur = p->h.base;
        b->bump_end = p->h.end;
        b->bump_idx = 0;
        b->bump_start = 0;
        b->free_word = 0;
        b->pure_cards = 0;
        b->word_base = 0;
        b->next_word = 0;
        b->nwords = 0;
        RT_ATOMIC_ADD_RELAXED(&gc_alloc_since_gc, (size_t)p->h.nslots * p->h.slot_size);
        void *r = b->bump_cur;
        b->bump_cur += b->slot_size;
        size_t idx = b->bump_idx++;
        if (pool == 0) gc_set_slot_kind_idx(p, idx, kind);
        return r;
    }
}

static void *gc_alloc_large(size_t n, int atomic, uint8_t kind)
{
    if (!rt_gc_shutdown_hook) rt_gc_shutdown_hook = rt_gc_shutdown;
    if (n > SIZE_MAX - sizeof(gc_large)) rt_fail("MemoryError", "");
    /* Round medium-large total size (<= 256 KB) to exact powers of two so OS malloc
     * reuses freed blocks cleanly without internal rounding waste or fragmentation. */
    size_t total = sizeof(gc_large) + n;
    if (total <= ((size_t)256 << 10)) {
        size_t r = 4096u;
        while (r < total) r <<= 1;
        total = r;
    }
    size_t alloc_n = total - sizeof(gc_large);
    rt_gc_safepoint();
    size_t since = RT_ATOMIC_LOAD_RELAXED(&gc_alloc_since_gc);
    if (!gc_collecting && rt_gc_stack_base && since > 0 && since + alloc_n >= gc_threshold) {
        gc_trigger_collect(1, 1, 0);
    }
    gc_large *l = atomic ? malloc(total) : calloc(1, total);
    if (!l) {
        if (!gc_collecting && rt_gc_stack_base) {
            gc_trigger_collect(1, 1, 1);
            l = atomic ? malloc(total) : calloc(1, total);
        }
        if (!l) rt_fail("MemoryError", "");
    }
    gc_lock();
    l->h.next = gc_young_large_list;
    l->h.size = alloc_n;
    l->h.wb.atomic = (uint8_t)atomic;
    l->h.wb.mark = 0;
    l->h.wb.kind = kind;
    uint8_t cshift = 8;
    while (cshift < 24 && alloc_n > ((size_t)64 << cshift)) cshift++;
    l->h.wb.cshift = cshift;
    l->h.wb.on_rem = 0;
    RT_ATOMIC_STORE_RELAXED(&l->h.wb.wb_skip, ~0ULL);
    gc_young_large_list = l;
    gc_nyoung_large++;
    gc_nlarge++;
    uintptr_t base = (uintptr_t)(l + 1);
    uintptr_t end = base + alloc_n;
    if (base < gc_large_min) gc_large_min = base;
    if (end > gc_large_max) gc_large_max = end;
    if (base < gc_min_addr) gc_min_addr = base;
    if (end > gc_max_addr) gc_max_addr = end;
    RT_ATOMIC_ADD_RELAXED(&gc_alloc_since_gc, alloc_n);
    if (alloc_n >= gc_threshold) {
        size_t bump = gc_threshold < GC_MIN_THRESHOLD ? GC_MIN_THRESHOLD : gc_threshold;
        gc_threshold = alloc_n + bump;
    }
    gc_unlock();
    return (void *)(l + 1);
}

void *rt_alloc(size_t n)
{
    if (n <= GC_SMALL_MAX) {
        size_t c = gc_size_class(n, 0);
        gc_bin *b = &gc_cur_mcache()->bins[2][c];
        if (b->bump_cur < b->bump_end) {
            void *p = b->bump_cur;
            b->bump_cur += b->slot_size;
            b->bump_idx++;
            return p;
        }
        uint64_t fw = b->free_word;
        if (fw || (b->next_word < b->nwords && gc_bin_next_word(b) && (fw = b->free_word) != 0)) {
            unsigned bit = gc_ctz64(fw);
            b->free_word = fw & (fw - 1u);
            size_t idx = (size_t)b->word_base + bit;
            void *p = b->cur_page->h.base + idx * b->slot_size;
            gc_zero_slot(p, c);
            return p;
        }
        return gc_refill(c, 2, 1, RT_GCK_CONSERVATIVE);
    }
    return gc_alloc_large(n, 0, RT_GCK_CONSERVATIVE);
}

void *rt_alloc_uninit(size_t n)
{
    if (n <= GC_SMALL_MAX) {
        size_t c = gc_size_class(n, 0);
        gc_bin *b = &gc_cur_mcache()->bins[2][c];
        if (b->bump_cur < b->bump_end) {
            void *p = b->bump_cur;
            b->bump_cur += b->slot_size;
            b->bump_idx++;
            return p;
        }
        uint64_t fw = b->free_word;
        if (fw || (b->next_word < b->nwords && gc_bin_next_word(b) && (fw = b->free_word) != 0)) {
            unsigned bit = gc_ctz64(fw);
            b->free_word = fw & (fw - 1u);
            size_t idx = (size_t)b->word_base + bit;
            return b->cur_page->h.base + idx * b->slot_size;
        }
        return gc_refill(c, 2, 0, RT_GCK_CONSERVATIVE);
    }
    return gc_alloc_large(n, 0, RT_GCK_CONSERVATIVE);
}

void *rt_alloc_kind(size_t n, uint8_t kind)
{
    if (kind == RT_GCK_CONSERVATIVE) return rt_alloc(n);
    if (n <= GC_SMALL_MAX) {
        size_t c = gc_size_class(n, 0);
        gc_bin *b = &gc_cur_mcache()->bins[0][c];
        if (b->bump_cur < b->bump_end) {
            void *p = b->bump_cur;
            b->bump_cur += b->slot_size;
            gc_set_slot_kind_idx(b->cur_page, b->bump_idx++, kind);
            return p;
        }
        uint64_t fw = b->free_word;
        if (fw || (b->next_word < b->nwords && gc_bin_next_word(b) && (fw = b->free_word) != 0)) {
            unsigned bit = gc_ctz64(fw);
            b->free_word = fw & (fw - 1u);
            size_t idx = (size_t)b->word_base + bit;
            void *p = b->cur_page->h.base + idx * b->slot_size;
            gc_zero_slot(p, c);
            gc_set_slot_kind_idx(b->cur_page, idx, kind);
            return p;
        }
        return gc_refill(c, 0, 1, kind);
    }
    return gc_alloc_large(n, 0, kind);
}

void *rt_alloc_kind_uninit(size_t n, uint8_t kind)
{
    if (kind == RT_GCK_CONSERVATIVE) return rt_alloc_uninit(n);
    if (n <= GC_SMALL_MAX) {
        size_t c = gc_size_class(n, 0);
        gc_bin *b = &gc_cur_mcache()->bins[0][c];
        if (b->bump_cur < b->bump_end) {
            void *p = b->bump_cur;
            b->bump_cur += b->slot_size;
            gc_set_slot_kind_idx(b->cur_page, b->bump_idx++, kind);
            return p;
        }
        uint64_t fw = b->free_word;
        if (fw || (b->next_word < b->nwords && gc_bin_next_word(b) && (fw = b->free_word) != 0)) {
            unsigned bit = gc_ctz64(fw);
            b->free_word = fw & (fw - 1u);
            size_t idx = (size_t)b->word_base + bit;
            void *p = b->cur_page->h.base + idx * b->slot_size;
            gc_set_slot_kind_idx(b->cur_page, idx, kind);
            return p;
        }
        return gc_refill(c, 0, 0, kind);
    }
    return gc_alloc_large(n, 0, kind);
}

void *rt_alloc_atomic(size_t n)
{
    if (n <= GC_SMALL_MAX) {
        size_t c = gc_size_class(n, 1);
        gc_bin *b = &gc_cur_mcache()->bins[1][c];
        if (b->bump_cur < b->bump_end) {
            void *p = b->bump_cur;
            b->bump_cur += b->slot_size;
            b->bump_idx++;
            return p;
        }
        uint64_t fw = b->free_word;
        if (fw || (b->next_word < b->nwords && gc_bin_next_word(b) && (fw = b->free_word) != 0)) {
            unsigned bit = gc_ctz64(fw);
            b->free_word = fw & (fw - 1u);
            size_t idx = (size_t)b->word_base + bit;
            return b->cur_page->h.base + idx * b->slot_size;
        }
        return gc_refill(c, 1, 0, 0);
    }
    return gc_alloc_large(n, 1, 0);
}
