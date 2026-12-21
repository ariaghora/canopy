/* canopy runtime: minor/major collection orchestration, page/large-object sweep, weak hooks,
 * __del__ finalizer dispatch, and rt_gc_collect/rt_gc_shutdown.
 * Plain ISO C11. Included by runtime/rt_gc.c after rt_gc_mark.inc. */

static void gc_collect_body(int scan_stack, int run_finalizers, int force_major, const void *regs_ptr, size_t regs_size)
{
    int stw_held = 0;
    if (rt_mt_is_active()) {
        if (!rt_stw_begin(regs_ptr, regs_size)) return;
        stw_held = 1;
    }
    if (gc_collecting) {
        if (stw_held) rt_stw_end();
        return;
    }
    gc_collecting = 1;
    gc_flush_bins();
    if (gc_imm_dirty) force_major = 1;
    int is_major = force_major || !rt_gc_gen_active || gc_live_bytes >= gc_major_threshold || gc_minor_count >= GC_MAX_MINORS;
    gc_cur_is_major = is_major;
    int imm_d = RT_ATOMIC_LOAD_RELAXED(&gc_imm_depth);
    if (is_major) gc_imm_dirty = (imm_d > 0);
    else if (imm_d > 0) gc_imm_dirty = 1;
    if (is_major) {
        for (gc_page *p = gc_all_pages; p; p = p->h.next_all) {
            size_t nwords = ((size_t)p->h.nslots + 63u) >> 6;
            p->h.on_queue = 0;
            p->h.on_rem = 0;
            p->h.dirty_cards = 0;
            RT_ATOMIC_STORE_RELAXED(&p->h.wb_skip, ~0ULL);
            p->h.has_old = 0;
            p->h.has_cons_old = 0;
            if (!p->h.atomic) {
                for (size_t w = 0; w < nwords; w++) {
                    p->h.bits[w].mark = 0;
                    p->h.u.sc.scanned[w] = 0;
                }
            } else {
                for (size_t w = 0; w < nwords; w++) {
                    gc_page_bp(p, w)->mark = 0;
                }
            }
        }
        gc_rem_pages_len = 0;
        gc_rem_large_len = 0;
        gc_rem_large_overflow = 0;
    }
    gc_prepare_large_for_gc(is_major);
    if (is_major || !gc_flat_complete || gc_flat_need_rebuild) {
        gc_prepare_flat_map();
        gc_flat_need_rebuild = 0;
    }
    uintptr_t ylmin = UINTPTR_MAX, ylmax = 0;
    if (!is_major && gc_young_large_len > 0) {
        ylmin = (uintptr_t)(gc_young_large[0] + 1);
        for (size_t i = 0; i < gc_young_large_len; i++) {
            gc_large *l = gc_young_large[i];
            uintptr_t le = (uintptr_t)(l + 1) + l->h.size;
            if (le > ylmax) ylmax = le;
        }
    }
    if (!is_major && gc_flat_complete && gc_minor_fbits) {
        size_t fwords = ((gc_flat_span >> GC_PAGE_SHIFT) + 63u) >> 6;
        for (size_t i = 0; i < fwords; i++) RT_ATOMIC_STORE_RELAXED(&gc_minor_fbits[i], 0ULL);
        uintptr_t mmin = ylmin, mmax = ylmax;
        if (gc_dirty_overflow) {
            for (gc_page *p = gc_all_pages; p; p = p->h.next_all) {
                if (!p->h.alloc_dirty) continue;
                size_t pg = (size_t)(((uintptr_t)p - gc_flat_base) >> GC_PAGE_SHIFT);
                RT_ATOMIC_OR_RELAXED(&gc_minor_fbits[pg >> 6], (uint64_t)1 << (pg & 63u));
                if ((uintptr_t)p->h.base < mmin) mmin = (uintptr_t)p->h.base;
                if ((uintptr_t)p->h.end > mmax) mmax = (uintptr_t)p->h.end;
            }
        } else {
            for (size_t i = 0; i < gc_dirty_pages_len; i++) {
                gc_page *p = gc_dirty_pages[i];
                size_t pg = (size_t)(((uintptr_t)p - gc_flat_base) >> GC_PAGE_SHIFT);
                RT_ATOMIC_OR_RELAXED(&gc_minor_fbits[pg >> 6], (uint64_t)1 << (pg & 63u));
                if ((uintptr_t)p->h.base < mmin) mmin = (uintptr_t)p->h.base;
                if ((uintptr_t)p->h.end > mmax) mmax = (uintptr_t)p->h.end;
            }
        }
        gc_mark_fbits = gc_minor_fbits;
        gc_mark_min = mmin;
        gc_mark_max = mmax;
        gc_mark_lmin = ylmin;
        gc_mark_lmax = ylmax;
        gc_mark_large_arr = gc_young_large;
        gc_mark_large_len = gc_young_large_len;
    } else {
        gc_mark_fbits = gc_flat_bits;
        gc_mark_min = gc_min_addr;
        gc_mark_max = gc_max_addr;
        if (is_major) {
            gc_mark_lmin = gc_large_min;
            gc_mark_lmax = gc_large_max;
            gc_mark_large_arr = gc_old_large_sorted;
            gc_mark_large_len = gc_old_large_len;
        } else {
            gc_mark_lmin = ylmin;
            gc_mark_lmax = ylmax;
            gc_mark_large_arr = gc_young_large;
            gc_mark_large_len = gc_young_large_len;
        }
    }
    gc_prepare_pq();
    gc_mark_overflow = 0;
    gc_mstack_len = 0;

    /* Phase 1: in minor GC, scan remembered old->young sources first (while scanned[] is pure pre-minor old) */
    if (!is_major) {
        gc_scan_ctx rctx;
        gc_init_scan_ctx(&rctx);
        if (rctx.span != 0u) {
            gc_scan_remembered(&rctx);
        } else {
            for (size_t i = 0; i < gc_rem_pages_len; i++) {
                gc_page *p = gc_rem_pages[i];
                p->h.dirty_cards = 0;
                RT_ATOMIC_STORE_RELAXED(&p->h.wb_skip, (p->h.pool == 0 && p->h.has_old) ? 0ULL : ~0ULL);
                p->h.on_rem = 0;
            }
            gc_rem_pages_len = 0;
            if (gc_rem_large_overflow) {
                for (size_t i = 0; i < gc_old_large_len; i++) {
                    gc_large *l = gc_old_large_sorted[i];
                    if (l->h.wb.mark && !l->h.wb.atomic && l->h.wb.kind != RT_GCK_CONSERVATIVE) {
                        RT_ATOMIC_STORE_RELAXED(&l->h.wb.wb_skip, 0ULL);
                    }
                    l->h.wb.on_rem = 0;
                }
                gc_rem_large_overflow = 0;
            } else {
                for (size_t i = 0; i < gc_rem_large_len; i++) {
                    gc_large *l = gc_rem_large[i];
                    if (l->h.wb.mark && !l->h.wb.atomic && l->h.wb.kind != RT_GCK_CONSERVATIVE) {
                        RT_ATOMIC_STORE_RELAXED(&l->h.wb.wb_skip, 0ULL);
                    }
                    l->h.wb.on_rem = 0;
                }
            }
            gc_rem_large_len = 0;
        }
    }
    /* Mark from saved registers, caller stack (all live threads), and per-thread roots */
    rt_thread_state *self_ts = rt_tls_get();
    if (scan_stack && self_ts->stack_base && regs_ptr) {
        gc_scan_range(regs_ptr, regs_size);
        uintptr_t base = self_ts->stack_base;
        uintptr_t rlo = (uintptr_t)regs_ptr;
        uintptr_t rhi = rlo + regs_size;
        uintptr_t lo = rlo < base ? rhi : base;
        uintptr_t hi = rlo < base ? base : rlo;
        lo = (lo + sizeof(uintptr_t) - 1u) & ~(sizeof(uintptr_t) - 1u);
        hi = hi & ~(sizeof(uintptr_t) - 1u);
        if (hi > lo) gc_scan_range((const void *)lo, (size_t)(hi - lo));
    }
    if (rt_threads_head) {
        for (rt_thread_state *t = rt_threads_head; t; t = t->next) {
            if (t != self_ts && scan_stack && t->stack_base && t->gc_sp) {
                gc_scan_range(&t->gc_regs, sizeof t->gc_regs);
                uintptr_t base = t->stack_base;
                uintptr_t sp = t->gc_sp;
                uintptr_t lo = sp < base ? sp : base;
                uintptr_t hi = sp < base ? base : sp;
                lo = (lo + sizeof(uintptr_t) - 1u) & ~(sizeof(uintptr_t) - 1u);
                hi = hi & ~(sizeof(uintptr_t) - 1u);
                if (hi > lo) gc_scan_range((const void *)lo, (size_t)(hi - lo));
            }
            rt_val tvals[7] = {
                t->cur_exc, t->handled, t->aug_a, t->aug_b,
                t->ctx_current, t->local_dict, t->pending_exc,
            };
            gc_scan_range(tvals, sizeof tvals);
            if (t->cls_ns_top > 0) gc_scan_range(t->cls_ns_stack, (size_t)t->cls_ns_top * sizeof(rt_val));
            if (t->repr_len > 0 && t->repr_stack) gc_scan_range(t->repr_stack, (size_t)t->repr_len * sizeof(const void *));
        }
    } else {
        rt_thread_state *t = &rt_main_tls;
        rt_val tvals[7] = {
            t->cur_exc, t->handled, t->aug_a, t->aug_b,
            t->ctx_current, t->local_dict, t->pending_exc,
        };
        gc_scan_range(tvals, sizeof tvals);
        if (t->cls_ns_top > 0) gc_scan_range(t->cls_ns_stack, (size_t)t->cls_ns_top * sizeof(rt_val));
        if (t->repr_len > 0 && t->repr_stack) gc_scan_range(t->repr_stack, (size_t)t->repr_len * sizeof(const void *));
    }
    gc_mark_runtime_roots(is_major);
    gc_drain_marks();

    /* Phase 2: detect unreachable finalizable objects (never finalize twice), queue and rescue them */
    if (gc_nfin > 0) {
        size_t qstart = gc_fin_qtail;
        size_t keep = 0;
        for (size_t i = 0; i < gc_nfin; i++) {
            rt_obj *o = gc_fin_list[i];
            if (rt_gc_is_marked(o)) {
                gc_fin_list[keep++] = o;
            } else {
                gc_enqueue_finalizer(o);
            }
        }
        gc_nfin = keep;
        if (gc_fin_qtail > qstart) {
            for (size_t i = qstart; i < gc_fin_qtail; i++) {
                gc_mark_ptr((uintptr_t)gc_fin_queue[i]);
            }
            gc_drain_marks();
        }
    }

    /* Phase 3: weak caches (before any dead blocks are freed or reused) */
    for (size_t i = 0; i < gc_nsweep_hooks; i++) {
        gc_sweep_hooks[i]();
    }

    /* Phase 4: sweep small pages and large objects */
    gc_cons_old_len = 0;
    if (is_major) gc_cons_large_len = 0;
    gc_dirty_pages_len = 0;
    gc_dirty_overflow = 0;
    gc_page *high_tail[GC_NPOOLS][GC_NCLASSES];
    gc_page *low_avail[GC_NPOOLS][GC_NCLASSES];
    for (int a = 0; a < GC_NPOOLS; a++) {
        for (int c = 0; c < GC_NCLASSES; c++) {
            gc_avail[a][c] = NULL;
            high_tail[a][c] = NULL;
            low_avail[a][c] = NULL;
        }
    }
    size_t live_bytes = 0;
    size_t freed_pages = 0;
    uintptr_t new_min = UINTPTR_MAX, new_max = 0;
    gc_page **pp = &gc_all_pages;
    while (*pp) {
        gc_page *p = *pp;
        size_t live;
        if (!is_major && !p->h.alloc_dirty) {
            live = p->h.live_count;
            p->h.on_queue = 0;
        } else {
            live = 0;
            size_t nwords = ((size_t)p->h.nslots + 63u) >> 6;
            if (!p->h.atomic) {
                p->h.on_queue = 0;
                for (size_t w = 0; w < nwords; w++) {
                    uint64_t m = p->h.bits[w].mark;
                    p->h.bits[w].alloc = m;
                    p->h.u.sc.scanned[w] = m;
                    if (m) live += gc_popcount64(m);
                }
                RT_ATOMIC_STORE_RELAXED(&p->h.wb_skip, (p->h.pool == 0 && live > 0) ? 0ULL : ~0ULL);
                p->h.has_cons_old = (p->h.pool == 2 && live > 0) ? 1 : 0;
            } else {
                for (size_t w = 0; w < nwords; w++) {
                    gc_bit_pair *bp = gc_page_bp(p, w);
                    uint64_t m = bp->mark;
                    bp->alloc = m;
                    if (m) live += gc_popcount64(m);
                }
                RT_ATOMIC_STORE_RELAXED(&p->h.wb_skip, ~0ULL);
            }
            p->h.live_count = (uint16_t)live;
            p->h.alloc_dirty = 0;
            p->h.dirty_cards = 0;
            p->h.on_rem = 0;
        }
        if (live == 0) {
            *pp = p->h.next_all;
            gc_npages--;
            freed_pages++;
            if (gc_flat_complete) {
                uintptr_t foff = (uintptr_t)p - gc_flat_base;
                if (foff < gc_flat_span) {
                    size_t pg = (size_t)(foff >> GC_PAGE_SHIFT);
                    uint64_t pbit = (uint64_t)1 << (pg & 63u);
                    RT_ATOMIC_STORE_RELAXED(&gc_flat_bits[pg >> 6], RT_ATOMIC_LOAD_RELAXED(&gc_flat_bits[pg >> 6]) & ~pbit);
                    if (gc_old_p0_fbits) gc_old_p0_fbits[pg >> 6] &= ~pbit;
                }
            }
            if (gc_free_pages_len < GC_FREE_PAGES_MAX) {
                gc_free_pages[gc_free_pages_len++] = p;
            } else {
                free(p);
            }
        } else {
            p->h.has_old = 1;
            if (p->h.pool == 0 && gc_flat_complete && gc_old_p0_fbits) {
                uintptr_t foff = (uintptr_t)p - gc_flat_base;
                if (foff < gc_flat_span) {
                    size_t pg = (size_t)(foff >> GC_PAGE_SHIFT);
                    gc_old_p0_fbits[pg >> 6] |= (uint64_t)1 << (pg & 63u);
                }
            }
            if (p->h.has_cons_old) gc_cons_old_push(p);
            live_bytes += live * p->h.slot_size;
            if ((uintptr_t)p->h.base < new_min) new_min = (uintptr_t)p->h.base;
            if ((uintptr_t)p->h.end > new_max) new_max = (uintptr_t)p->h.end;
            if (p->h.pool == 0 ? (live * 4u < (size_t)p->h.nslots * 3u) : (live < p->h.nslots)) {
                uint8_t a = p->h.pool, c = p->h.cls_idx;
                if (live * 2u < p->h.nslots) {
                    p->h.next_avail = gc_avail[a][c];
                    gc_avail[a][c] = p;
                    if (!high_tail[a][c]) high_tail[a][c] = p;
                } else {
                    p->h.next_avail = low_avail[a][c];
                    low_avail[a][c] = p;
                }
            } else {
                p->h.next_avail = NULL;
            }
            pp = &p->h.next_all;
        }
    }
    for (int a = 0; a < GC_NPOOLS; a++) {
        for (int c = 0; c < GC_NCLASSES; c++) {
            if (high_tail[a][c]) high_tail[a][c]->h.next_avail = low_avail[a][c];
            else gc_avail[a][c] = low_avail[a][c];
        }
    }
    if (freed_pages > 0 && !gc_flat_complete) gc_pdir_rebuild(64);

    if (is_major) {
        gc_old_large_bytes = 0;
        gc_old_lmin = UINTPTR_MAX;
        gc_old_lmax = 0;
        gc_old_any_lmin = UINTPTR_MAX;
        gc_old_any_lmax = 0;
        memset(gc_old_lbits, 0, sizeof gc_old_lbits);
        size_t keep = 0;
        for (size_t i = 0; i < gc_old_large_len; i++) {
            gc_large *l = gc_old_large_sorted[i];
            if (!l->h.wb.mark) {
                free(l);
            } else {
                gc_old_large_sorted[keep++] = l;
                l->h.wb.on_rem = 0;
                uintptr_t base = (uintptr_t)(l + 1);
                uintptr_t end = base + l->h.size;
                if (!l->h.wb.atomic) {
                    if (l->h.wb.kind == RT_GCK_CONSERVATIVE) {
                        RT_ATOMIC_STORE_RELAXED(&l->h.wb.wb_skip, ~0ULL);
                        gc_cons_large_push(l);
                    } else {
                        RT_ATOMIC_STORE_RELAXED(&l->h.wb.wb_skip, 0ULL);
                        if (base < gc_old_lmin) gc_old_lmin = base;
                        if (end > gc_old_lmax) gc_old_lmax = end;
                        gc_old_lbits_add(base, l->h.size);
                    }
                } else {
                    RT_ATOMIC_STORE_RELAXED(&l->h.wb.wb_skip, ~0ULL);
                }
                gc_old_large_bytes += l->h.size;
                if (base < gc_old_any_lmin) gc_old_any_lmin = base;
                if (end > gc_old_any_lmax) gc_old_any_lmax = end;
            }
        }
        gc_old_large_len = keep;
        gc_large **lp = &gc_young_large_list;
        while (*lp) {
            gc_large *l = *lp;
            if (!l->h.wb.mark) {
                *lp = l->h.next;
                gc_nyoung_large--;
                free(l);
            } else {
                l->h.wb.on_rem = 0;
                RT_ATOMIC_STORE_RELAXED(&l->h.wb.wb_skip, (!l->h.wb.atomic && l->h.wb.kind != RT_GCK_CONSERVATIVE) ? 0ULL : ~0ULL);
                uintptr_t base = (uintptr_t)(l + 1);
                uintptr_t end = base + l->h.size;
                if (!l->h.wb.atomic) {
                    if (l->h.wb.kind == RT_GCK_CONSERVATIVE) gc_cons_large_push(l);
                    else {
                        if (base < gc_old_lmin) gc_old_lmin = base;
                        if (end > gc_old_lmax) gc_old_lmax = end;
                        gc_old_lbits_add(base, l->h.size);
                    }
                }
                gc_old_large_bytes += l->h.size;
                if (base < gc_old_any_lmin) gc_old_any_lmin = base;
                if (end > gc_old_any_lmax) gc_old_any_lmax = end;
                lp = &l->h.next;
            }
        }
        gc_nlarge = gc_old_large_len + gc_nyoung_large;
    } else if (gc_young_large_len == gc_nyoung_large) {
        size_t promoted = 0;
        for (size_t i = 0; i < gc_young_large_len; i++) {
            gc_large *l = gc_young_large[i];
            if (!l->h.wb.mark) {
                free(l);
            } else {
                gc_young_large[promoted++] = l;
                l->h.wb.on_rem = 0;
                uintptr_t base = (uintptr_t)(l + 1);
                uintptr_t end = base + l->h.size;
                if (!l->h.wb.atomic) {
                    if (l->h.wb.kind == RT_GCK_CONSERVATIVE) {
                        RT_ATOMIC_STORE_RELAXED(&l->h.wb.wb_skip, ~0ULL);
                        gc_cons_large_push(l);
                    } else {
                        RT_ATOMIC_STORE_RELAXED(&l->h.wb.wb_skip, 0ULL);
                        if (base < gc_old_lmin) gc_old_lmin = base;
                        if (end > gc_old_lmax) gc_old_lmax = end;
                        gc_old_lbits_add(base, l->h.size);
                    }
                } else {
                    RT_ATOMIC_STORE_RELAXED(&l->h.wb.wb_skip, ~0ULL);
                }
                gc_old_large_bytes += l->h.size;
                if (base < gc_old_any_lmin) gc_old_any_lmin = base;
                if (end > gc_old_any_lmax) gc_old_any_lmax = end;
            }
        }
        gc_young_large_list = NULL;
        gc_nyoung_large = 0;
        gc_young_large_len = 0;
        if (promoted > 0 && !gc_merge_large_into_old(gc_young_large, promoted)) {
            for (size_t i = promoted; i > 0; i--) {
                gc_young_large[i - 1u]->h.next = gc_young_large_list;
                gc_young_large_list = gc_young_large[i - 1u];
                gc_nyoung_large++;
            }
        }
        gc_nlarge = gc_old_large_len + gc_nyoung_large;
    } else {
        gc_large **lp = &gc_young_large_list;
        while (*lp) {
            gc_large *l = *lp;
            if (!l->h.wb.mark) {
                *lp = l->h.next;
                gc_nyoung_large--;
                free(l);
            } else {
                l->h.wb.on_rem = 0;
                RT_ATOMIC_STORE_RELAXED(&l->h.wb.wb_skip, (!l->h.wb.atomic && l->h.wb.kind != RT_GCK_CONSERVATIVE) ? 0ULL : ~0ULL);
                uintptr_t base = (uintptr_t)(l + 1);
                uintptr_t end = base + l->h.size;
                if (!l->h.wb.atomic) {
                    if (l->h.wb.kind == RT_GCK_CONSERVATIVE) gc_cons_large_push(l);
                    else {
                        if (base < gc_old_lmin) gc_old_lmin = base;
                        if (end > gc_old_lmax) gc_old_lmax = end;
                        gc_old_lbits_add(base, l->h.size);
                    }
                }
                gc_old_large_bytes += l->h.size;
                if (base < gc_old_any_lmin) gc_old_any_lmin = base;
                if (end > gc_old_any_lmax) gc_old_any_lmax = end;
                lp = &l->h.next;
            }
        }
        gc_young_large_len = 0;
        gc_nlarge = gc_old_large_len + gc_nyoung_large;
    }
    live_bytes += gc_old_large_bytes;
    if (gc_old_any_lmin < new_min) new_min = gc_old_any_lmin;
    if (gc_old_any_lmax > new_max) new_max = gc_old_any_lmax;
    gc_large_min = gc_old_any_lmin;
    gc_large_max = gc_old_any_lmax;
    gc_min_addr = new_min;
    gc_max_addr = new_max;
    gc_live_bytes = live_bytes;
    RT_ATOMIC_STORE_RELAXED(&gc_alloc_since_gc, 0);
    if (is_major) {
        gc_minor_count = 0;
        size_t mth = live_bytes + (live_bytes >> 1);
        if (mth < GC_MAJOR_MIN_THRESHOLD) mth = GC_MAJOR_MIN_THRESHOLD;
        gc_major_threshold = mth;
    } else {
        gc_minor_count++;
    }
    size_t minor_th = live_bytes >> 1;
    if (minor_th < GC_MINOR_MIN_THRESHOLD) minor_th = GC_MINOR_MIN_THRESHOLD;
    if (minor_th > GC_MINOR_MAX_THRESHOLD) minor_th = GC_MINOR_MAX_THRESHOLD;
    gc_threshold = minor_th;
    if (gc_flat_complete && gc_old_p0_fbits) {
        rt_gc_wb_st.flat_base = gc_flat_base;
        rt_gc_wb_st.flat_span = gc_flat_span;
        rt_gc_wb_st.old_p0_fbits = gc_old_p0_fbits;
        rt_gc_wb_st.all_fbits = gc_flat_bits;
        rt_gc_wb_st.old_lbits = gc_old_lbits;
        rt_gc_wb_st.old_lmin = gc_old_lmin;
        rt_gc_wb_st.old_lspan = gc_old_lmax > gc_old_lmin ? gc_old_lmax - gc_old_lmin : 0u;
    } else {
        rt_gc_wb_st.flat_base = 0;
        rt_gc_wb_st.flat_span = 0;
        rt_gc_wb_st.old_p0_fbits = NULL;
        rt_gc_wb_st.all_fbits = NULL;
        rt_gc_wb_st.old_lbits = NULL;
        rt_gc_wb_st.old_lmin = 0;
        rt_gc_wb_st.old_lspan = UINTPTR_MAX;
    }
    rt_gc_wb_st.active = 1;
    rt_gc_gen_active = 1;
    gc_collecting = 0;
    if (stw_held) rt_stw_end();

    /* Phase 5: run queued finalizers outside the collecting lock */
    if (rt_pybridge_ops && rt_pybridge_ops->drain_dead) rt_pybridge_ops->drain_dead();
    if (run_finalizers && gc_weakref_drain) gc_weakref_drain();
    if (run_finalizers) gc_drain_finalizers();
}

static void (*volatile gc_collect_body_fn)(int, int, int, const void *, size_t) = gc_collect_body;

/* Invoked through a volatile function pointer so -O2 cannot inline it into callers.
 * Its tiny frame captures all live callee-saved registers into `regs`, and `gc_collect_body`
 * scans `regs` plus only the caller stack above `regs` — never dead scratch slots inside
 * `gc_collect_body` itself. */
static void gc_collect_entry(int scan_stack, int run_finalizers, int force_major)
{
    if (gc_collecting) return;
    if (scan_stack && rt_gc_stack_base) {
        jmp_buf regs;
        memset(&regs, 0, sizeof regs);
        if (setjmp(regs) != 0) return;
        gc_collect_body_fn(1, run_finalizers, force_major, &regs, sizeof regs);
    } else {
        gc_collect_body_fn(0, run_finalizers, force_major, NULL, 0);
    }
}

static void (*volatile gc_collect_internal)(int, int, int) = gc_collect_entry;

void rt_gc_collect(void)
{
    gc_collect_internal(1, 1, 1);
}

static void rt_gc_shutdown(void)
{
    if (gc_nfin == 0 && gc_fin_qhead >= gc_fin_qtail) return;
    /* First collect unreachable objects (stack is back at main) and run their __del__. */
    gc_collect_internal(0, 1, 1);
    /* Then run __del__ once on any remaining unfinalized objects (e.g. still held by module globals),
     * bounded to the objects present before shutdown so infinite creation in __del__ cannot loop. */
    if (gc_nfin > 0) {
        size_t n = gc_nfin;
        for (size_t i = 0; i < n; i++) gc_enqueue_finalizer(gc_fin_list[i]);
        gc_nfin = 0;
        gc_drain_finalizers();
    }
}


static void gc_trigger_collect(int scan_stack, int run_finalizers, int force_major)
{
    gc_collect_internal(scan_stack, run_finalizers, force_major);
}
