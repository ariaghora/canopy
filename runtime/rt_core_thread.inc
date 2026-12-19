/* canopy runtime: free-threaded (no-GIL) POSIX native core `_thread` (C in CPython: Modules/_threadmodule.c).
 *
 * Provides real OS threads (start_new_thread, start_new, start_joinable_thread, _ThreadHandle, _shutdown),
 * real OS-backed LockType / lock and RLock with GC-detached blocking waits and timeouts, per-thread _local,
 * get_ident, get_native_id, _get_main_thread_ident, _count, stack_size, exit, interrupt_main, and _excepthook. */

#define THR_TIMEOUT_MAX 9223372036.0
#define THR_DEFAULT_STACK_SIZE ((size_t)8u << 20)

#if defined(__unix__) || defined(__APPLE__)

typedef struct rt_thr_sync {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    void *owner_obj;
    struct rt_thr_sync *next;
} rt_thr_sync;

typedef struct rt_thr_handle_state {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int64_t ident;
    int done;
    int refcnt;
    int daemon;
    void *owner_obj;
    struct rt_thr_handle_state *next;
} rt_thr_handle_state;

typedef struct rt_thr_nd_node {
    rt_thr_handle_state *hs;
    struct rt_thr_nd_node *next;
} rt_thr_nd_node;

static pthread_mutex_t thr_meta_mu = PTHREAD_MUTEX_INITIALIZER;
static rt_thr_sync *thr_sync_head;
static rt_thr_handle_state *thr_hstate_head;
static rt_thr_nd_node *thr_nd_head;
static int thr_sweep_registered;
static rt_atomic_int thr_live_count;
static rt_atomic_size thr_cfg_stack_size;
static rt_atomic_u64 thr_local_seq;

static void thr_hstate_unref_locked(rt_thr_handle_state *hs)
{
    if (!hs) return;
    if (--hs->refcnt > 0) return;
    rt_thr_handle_state **pp = &thr_hstate_head;
    while (*pp) {
        if (*pp == hs) { *pp = hs->next; break; }
        pp = &(*pp)->next;
    }
    pthread_cond_destroy(&hs->cv);
    pthread_mutex_destroy(&hs->mu);
    free(hs);
}

static void thr_sync_sweep(void)
{
    rt_thr_sync **sp = &thr_sync_head;
    while (*sp) {
        rt_thr_sync *s = *sp;
        if (!rt_gc_is_marked(s->owner_obj)) {
            *sp = s->next;
            pthread_cond_destroy(&s->cv);
            pthread_mutex_destroy(&s->mu);
            free(s);
        } else {
            sp = &s->next;
        }
    }
    rt_thr_handle_state **hp = &thr_hstate_head;
    while (*hp) {
        rt_thr_handle_state *hs = *hp;
        if (hs->owner_obj && !rt_gc_is_marked(hs->owner_obj)) {
            hs->owner_obj = NULL;
            if (--hs->refcnt == 0) {
                *hp = hs->next;
                pthread_cond_destroy(&hs->cv);
                pthread_mutex_destroy(&hs->mu);
                free(hs);
                continue;
            }
        }
        hp = &hs->next;
    }
}

static void thr_ensure_sweep_hook(void)
{
    if (!thr_sweep_registered) {
        thr_sweep_registered = 1;
        rt_gc_add_sweep_hook(thr_sync_sweep);
    }
}

static int thr_abs_deadline(double timeout, struct timespec *out)
{
    if (clock_gettime(CLOCK_REALTIME, out) != 0) return -1;
    double clamped = timeout > 315360000.0 ? 315360000.0 : timeout;
    time_t sec = (time_t)clamped;
    long nsec = (long)((clamped - (double)sec) * 1000000000.0);
    if (nsec < 0) nsec = 0;
    out->tv_sec += sec;
    out->tv_nsec += nsec;
    if (out->tv_nsec >= 1000000000L) {
        out->tv_sec += 1;
        out->tv_nsec -= 1000000000L;
    }
    return 0;
}

#else
typedef struct rt_thr_sync { int dummy; } rt_thr_sync;
typedef struct rt_thr_handle_state { int64_t ident; int done; } rt_thr_handle_state;
static rt_atomic_int thr_live_count;
static rt_atomic_size thr_cfg_stack_size;
static rt_atomic_u64 thr_local_seq;
#endif

typedef struct rt_lock_obj {
    rt_obj hdr;
    int locked;
    rt_atomic_uptr sync;
} rt_lock_obj;

typedef struct rt_rlock_obj {
    rt_obj hdr;
    int64_t owner;
    int64_t count;
    rt_atomic_uptr sync;
} rt_rlock_obj;

static rt_class thr_lock_class;
static rt_class thr_rlock_class;
rt_class rt_nc_thread_local;
static int thr_classes_ready;

static void thr_check_acquire_args(rt_val blocking_v, rt_val timeout_v, int *blocking_out, double *timeout_out)
{
    int blocking = rt_val_truthy(blocking_v) ? 1 : 0;
    double timeout = -1.0;
    if (rt_val_is_int(timeout_v) || rt_val_is_bool(timeout_v)) timeout = (double)rt_val_i48(timeout_v);
    else if (rt_val_is_float(timeout_v)) timeout = rt_val_flt(timeout_v);
    else if (rt_val_is_big(timeout_v)) timeout = rt_big_to_double(timeout_v);
    else rt_fail_fmt("TypeError", "must be real number, not %s", tag_name(timeout_v));
    if (isnan(timeout)) rt_fail("ValueError", "timeout value must be positive");
    if (!blocking && timeout != -1.0) rt_fail("ValueError", "can't specify a timeout for a non-blocking call");
    if (timeout < 0.0 && timeout != -1.0) rt_fail("ValueError", "timeout value must be positive");
    if (timeout > THR_TIMEOUT_MAX) rt_fail("OverflowError", "timeout value is too large");
    *blocking_out = blocking;
    *timeout_out = timeout;
}

/* ---------- LockType / lock ---------- */

static rt_lock_obj *lock_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &thr_lock_class))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a '_thread.lock' object", meth);
    return (rt_lock_obj *)rt_val_obj_ptr(a[0]);
}

static rt_thr_sync *lock_ensure_sync(rt_lock_obj *lk)
{
#if defined(__unix__) || defined(__APPLE__)
    rt_thr_sync *cur = (rt_thr_sync *)RT_ATOMIC_LOAD_ACQ(&lk->sync);
    if (cur) return cur;
    pthread_mutex_lock(&thr_meta_mu);
    cur = (rt_thr_sync *)RT_ATOMIC_LOAD_RELAXED(&lk->sync);
    if (!cur) {
        rt_thr_sync *s = (rt_thr_sync *)calloc(1, sizeof *s);
        if (!s) { pthread_mutex_unlock(&thr_meta_mu); rt_fail("MemoryError", "out of memory allocating lock"); }
        pthread_mutex_init(&s->mu, NULL);
        pthread_cond_init(&s->cv, NULL);
        s->owner_obj = lk;
        s->next = thr_sync_head;
        thr_sync_head = s;
        RT_ATOMIC_STORE_REL(&lk->sync, (uintptr_t)s);
        cur = s;
    }
    pthread_mutex_unlock(&thr_meta_mu);
    return cur;
#else
    (void)lk;
    return NULL;
#endif
}

static rt_val lock_acquire(rt_val *a, int64_t n)
{
    rt_lock_obj *lk = lock_self(a, n, "acquire");
    int blocking;
    double timeout;
    thr_check_acquire_args(a[1], a[2], &blocking, &timeout);
#if defined(__unix__) || defined(__APPLE__)
    if (rt_mt_is_active()) {
        rt_thr_sync *s = lock_ensure_sync(lk);
        struct timespec dl;
        int has_dl = (blocking && timeout > 0.0 && thr_abs_deadline(timeout, &dl) == 0);
        int acquired = 0;
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        pthread_mutex_lock(&s->mu);
        if (!lk->locked) {
            lk->locked = 1;
            acquired = 1;
        } else if (blocking && timeout != 0.0) {
            while (lk->locked) {
                int rc = has_dl ? pthread_cond_timedwait(&s->cv, &s->mu, &dl)
                                : pthread_cond_wait(&s->cv, &s->mu);
                if (!lk->locked) {
                    lk->locked = 1;
                    acquired = 1;
                    break;
                }
                if (has_dl && rc == ETIMEDOUT) break;
            }
        }
        pthread_mutex_unlock(&s->mu);
        rt_gc_detach_leave(&dg);
        return rt_val_bool(acquired);
    }
#endif
    if (!lk->locked) {
        lk->locked = 1;
        return rt_val_bool(1);
    }
    if (!blocking) return rt_val_bool(0);
    if (timeout >= 0.0) {
        if (timeout > 0.0) {
            rt_val sarg = rt_val_float(timeout);
            (void)tm_sleep(&sarg, 1);
        }
        return rt_val_bool(0);
    }
    rt_fail("RuntimeError", "cannot acquire already-locked _thread.lock in single-threaded canopy");
}

static rt_val lock_release(rt_val *a, int64_t n)
{
    rt_lock_obj *lk = lock_self(a, n, "release");
    if (n != 1) rt_fail_fmt("TypeError", "release() takes no arguments (%lld given)", (long long)(n - 1));
#if defined(__unix__) || defined(__APPLE__)
    if (rt_mt_is_active()) {
        rt_thr_sync *s = lock_ensure_sync(lk);
        pthread_mutex_lock(&s->mu);
        if (!lk->locked) {
            pthread_mutex_unlock(&s->mu);
            rt_fail("RuntimeError", "release unlocked lock");
        }
        lk->locked = 0;
        pthread_cond_signal(&s->cv);
        pthread_mutex_unlock(&s->mu);
        return rt_val_none();
    }
#endif
    if (!lk->locked) rt_fail("RuntimeError", "release unlocked lock");
    lk->locked = 0;
    return rt_val_none();
}

static rt_val lock_locked(rt_val *a, int64_t n)
{
    rt_lock_obj *lk = lock_self(a, n, "locked");
    if (n != 1) rt_fail_fmt("TypeError", "locked() takes no arguments (%lld given)", (long long)(n - 1));
#if defined(__unix__) || defined(__APPLE__)
    if (rt_mt_is_active()) {
        rt_thr_sync *s = (rt_thr_sync *)RT_ATOMIC_LOAD_ACQ(&lk->sync);
        if (s) {
            pthread_mutex_lock(&s->mu);
            int v = lk->locked;
            pthread_mutex_unlock(&s->mu);
            return rt_val_bool(v);
        }
    }
#endif
    return rt_val_bool(lk->locked);
}

static rt_val lock_enter(rt_val *a, int64_t n)
{
    rt_val args[3] = { a[0], rt_val_bool(1), rt_val_float(-1.0) };
    (void)n;
    return lock_acquire(args, 3);
}

static rt_val lock_exit(rt_val *a, int64_t n)
{
    (void)n;
    return lock_release(a, 1);
}

static rt_val lock_repr(rt_val *a, int64_t n)
{
    rt_lock_obj *lk = lock_self(a, n, "__repr__");
    char buf[96];
    int len = snprintf(buf, sizeof buf, "<%s _thread.lock object at %p>", lk->locked ? "locked" : "unlocked", (void *)lk);
    return rt_val_str(make_str(buf, (size_t)len));
}

static rt_val lock_at_fork_reinit(rt_val *a, int64_t n)
{
    rt_lock_obj *lk = lock_self(a, n, "_at_fork_reinit");
    if (n != 1) rt_fail_fmt("TypeError", "_at_fork_reinit() takes no arguments (%lld given)", (long long)(n - 1));
    lk->locked = 0;
#if defined(__unix__) || defined(__APPLE__)
    RT_ATOMIC_STORE_RELAXED(&lk->sync, (uintptr_t)0);
#endif
    return rt_val_none();
}

/* ---------- RLock ---------- */

static rt_rlock_obj *rlock_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &thr_rlock_class))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a '_thread.RLock' object", meth);
    return (rt_rlock_obj *)rt_val_obj_ptr(a[0]);
}

static rt_thr_sync *rlock_ensure_sync(rt_rlock_obj *rk)
{
#if defined(__unix__) || defined(__APPLE__)
    rt_thr_sync *cur = (rt_thr_sync *)RT_ATOMIC_LOAD_ACQ(&rk->sync);
    if (cur) return cur;
    pthread_mutex_lock(&thr_meta_mu);
    cur = (rt_thr_sync *)RT_ATOMIC_LOAD_RELAXED(&rk->sync);
    if (!cur) {
        rt_thr_sync *s = (rt_thr_sync *)calloc(1, sizeof *s);
        if (!s) { pthread_mutex_unlock(&thr_meta_mu); rt_fail("MemoryError", "out of memory allocating RLock"); }
        pthread_mutex_init(&s->mu, NULL);
        pthread_cond_init(&s->cv, NULL);
        s->owner_obj = rk;
        s->next = thr_sync_head;
        thr_sync_head = s;
        RT_ATOMIC_STORE_REL(&rk->sync, (uintptr_t)s);
        cur = s;
    }
    pthread_mutex_unlock(&thr_meta_mu);
    return cur;
#else
    (void)rk;
    return NULL;
#endif
}

static rt_val rlock_init(rt_val *a, int64_t n)
{
    rt_rlock_obj *rk = rlock_self(a, n, "__init__");
    if (n != 1) rt_fail_fmt("TypeError", "RLock() takes no arguments (%lld given)", (long long)(n - 1));
    rk->owner = 0;
    rk->count = 0;
    RT_ATOMIC_STORE_RELAXED(&rk->sync, (uintptr_t)0);
    return rt_val_none();
}

static rt_val rlock_acquire(rt_val *a, int64_t n)
{
    rt_rlock_obj *rk = rlock_self(a, n, "acquire");
    int blocking;
    double timeout;
    thr_check_acquire_args(a[1], a[2], &blocking, &timeout);
    int64_t me = rt_tls_get()->ident;
    if (me == 0) me = 1;
#if defined(__unix__) || defined(__APPLE__)
    if (rt_mt_is_active()) {
        rt_thr_sync *s = rlock_ensure_sync(rk);
        struct timespec dl;
        int has_dl = (blocking && timeout > 0.0 && thr_abs_deadline(timeout, &dl) == 0);
        int acquired = 0;
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        pthread_mutex_lock(&s->mu);
        if (rk->count == 0) {
            rk->owner = me;
            rk->count = 1;
            acquired = 1;
        } else if (rk->owner == me) {
            rk->count++;
            acquired = 1;
        } else if (blocking && timeout != 0.0) {
            while (rk->count > 0 && rk->owner != me) {
                int rc = has_dl ? pthread_cond_timedwait(&s->cv, &s->mu, &dl)
                                : pthread_cond_wait(&s->cv, &s->mu);
                if (rk->count == 0) {
                    rk->owner = me;
                    rk->count = 1;
                    acquired = 1;
                    break;
                }
                if (has_dl && rc == ETIMEDOUT) break;
            }
        }
        pthread_mutex_unlock(&s->mu);
        rt_gc_detach_leave(&dg);
        return rt_val_bool(acquired);
    }
#endif
    if (rk->count == 0) rk->owner = me;
    rk->count++;
    return rt_val_bool(1);
}

static rt_val rlock_release(rt_val *a, int64_t n)
{
    rt_rlock_obj *rk = rlock_self(a, n, "release");
    if (n != 1) rt_fail_fmt("TypeError", "release() takes no arguments (%lld given)", (long long)(n - 1));
    int64_t me = rt_tls_get()->ident;
    if (me == 0) me = 1;
#if defined(__unix__) || defined(__APPLE__)
    if (rt_mt_is_active()) {
        rt_thr_sync *s = rlock_ensure_sync(rk);
        pthread_mutex_lock(&s->mu);
        if (rk->count <= 0 || rk->owner != me) {
            pthread_mutex_unlock(&s->mu);
            rt_fail("RuntimeError", "cannot release un-acquired lock");
        }
        rk->count--;
        if (rk->count == 0) {
            rk->owner = 0;
            pthread_cond_signal(&s->cv);
        }
        pthread_mutex_unlock(&s->mu);
        return rt_val_none();
    }
#endif
    if (rk->count <= 0) rt_fail("RuntimeError", "cannot release un-acquired lock");
    rk->count--;
    if (rk->count == 0) rk->owner = 0;
    return rt_val_none();
}

static rt_val rlock_is_owned(rt_val *a, int64_t n)
{
    rt_rlock_obj *rk = rlock_self(a, n, "_is_owned");
    if (n != 1) rt_fail_fmt("TypeError", "_is_owned() takes no arguments (%lld given)", (long long)(n - 1));
    int64_t me = rt_tls_get()->ident;
    if (me == 0) me = 1;
#if defined(__unix__) || defined(__APPLE__)
    if (rt_mt_is_active()) {
        rt_thr_sync *s = (rt_thr_sync *)RT_ATOMIC_LOAD_ACQ(&rk->sync);
        if (s) {
            pthread_mutex_lock(&s->mu);
            int owned = (rk->count > 0 && rk->owner == me);
            pthread_mutex_unlock(&s->mu);
            return rt_val_bool(owned);
        }
    }
#endif
    return rt_val_bool(rk->count > 0 && rk->owner == me);
}

static rt_val rlock_release_save(rt_val *a, int64_t n)
{
    rt_rlock_obj *rk = rlock_self(a, n, "_release_save");
    int64_t me = rt_tls_get()->ident;
    if (me == 0) me = 1;
    int64_t saved_count = 0, saved_owner = 0;
#if defined(__unix__) || defined(__APPLE__)
    if (rt_mt_is_active()) {
        rt_thr_sync *s = rlock_ensure_sync(rk);
        pthread_mutex_lock(&s->mu);
        if (rk->count <= 0 || rk->owner != me) {
            pthread_mutex_unlock(&s->mu);
            rt_fail("RuntimeError", "cannot release un-acquired lock");
        }
        saved_count = rk->count;
        saved_owner = rk->owner;
        rk->count = 0;
        rk->owner = 0;
        pthread_cond_signal(&s->cv);
        pthread_mutex_unlock(&s->mu);
    } else
#endif
    {
        if (rk->count <= 0) rt_fail("RuntimeError", "cannot release un-acquired lock");
        saved_count = rk->count;
        saved_owner = rk->owner ? rk->owner : me;
        rk->count = 0;
        rk->owner = 0;
    }
    rt_tuple *t = rt_tuple_new(2);
    t->items[0] = rt_val_int(saved_count);
    t->items[1] = rt_val_int(saved_owner);
    return rt_val_tuple(t);
}

static rt_val rlock_acquire_restore(rt_val *a, int64_t n)
{
    rt_rlock_obj *rk = rlock_self(a, n, "_acquire_restore");
    if (n != 2 || !rt_val_is_tuple(a[1]) || rt_val_tuple_ptr(a[1])->len != 2) rt_fail("TypeError", "expected a 2-tuple");
    int64_t cnt = tm_int_arg(rt_val_tuple_ptr(a[1])->items[0]);
    int64_t own = tm_int_arg(rt_val_tuple_ptr(a[1])->items[1]);
#if defined(__unix__) || defined(__APPLE__)
    if (rt_mt_is_active()) {
        rt_thr_sync *s = rlock_ensure_sync(rk);
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        pthread_mutex_lock(&s->mu);
        while (rk->count > 0) {
            pthread_cond_wait(&s->cv, &s->mu);
        }
        rk->count = cnt;
        rk->owner = own;
        pthread_mutex_unlock(&s->mu);
        rt_gc_detach_leave(&dg);
        return rt_val_none();
    }
#endif
    rk->count = cnt;
    rk->owner = own;
    return rt_val_none();
}

static rt_val rlock_enter(rt_val *a, int64_t n)
{
    rt_val args[3] = { a[0], rt_val_bool(1), rt_val_float(-1.0) };
    (void)n;
    return rlock_acquire(args, 3);
}

static rt_val rlock_exit(rt_val *a, int64_t n)
{
    (void)n;
    return rlock_release(a, 1);
}

static rt_val rlock_repr(rt_val *a, int64_t n)
{
    rt_rlock_obj *rk = rlock_self(a, n, "__repr__");
    char buf[128];
    int len = snprintf(buf, sizeof buf, "<%s _thread.RLock object owner=%lld count=%lld at %p>",
        rk->count > 0 ? "locked" : "unlocked", (long long)(rk->count > 0 ? rk->owner : 0), (long long)rk->count, (void *)rk);
    return rt_val_str(make_str(buf, (size_t)len));
}

static rt_val rlock_at_fork_reinit(rt_val *a, int64_t n)
{
    rt_rlock_obj *rk = rlock_self(a, n, "_at_fork_reinit");
    if (n != 1) rt_fail_fmt("TypeError", "_at_fork_reinit() takes no arguments (%lld given)", (long long)(n - 1));
    rk->owner = 0;
    rk->count = 0;
#if defined(__unix__) || defined(__APPLE__)
    RT_ATOMIC_STORE_RELAXED(&rk->sync, (uintptr_t)0);
#endif
    return rt_val_none();
}

static rt_val rlock_locked(rt_val *a, int64_t n)
{
    rt_rlock_obj *rk = rlock_self(a, n, "locked");
    if (n != 1) rt_fail_fmt("TypeError", "locked() takes no arguments (%lld given)", (long long)(n - 1));
#if defined(__unix__) || defined(__APPLE__)
    if (rt_mt_is_active()) {
        rt_thr_sync *s = (rt_thr_sync *)RT_ATOMIC_LOAD_ACQ(&rk->sync);
        if (s) {
            pthread_mutex_lock(&s->mu);
            int v = rk->count > 0;
            pthread_mutex_unlock(&s->mu);
            return rt_val_bool(v);
        }
    }
#endif
    return rt_val_bool(rk->count > 0);
}

/* ---------- Per-thread _local storage ---------- */

static rt_dict *thr_local_dict(rt_obj *self, int *is_new_out)
{
    const rt_name *lid_nm = rt_name_c("_lid");
    rt_val lid_v;
    int64_t lid;
    if (rt_obj_extra_get(self, lid_nm, &lid_v)) {
        lid = rt_val_i48(lid_v);
    } else {
        rt_obj_lock(self);
        if (rt_obj_extra_get(self, lid_nm, &lid_v)) {
            lid = rt_val_i48(lid_v);
        } else {
            lid = (int64_t)(RT_ATOMIC_ADD_RELAXED(&thr_local_seq, 1u) + 1u);
            rt_obj_extra_put(self, lid_nm, rt_val_int(lid));
            rt_obj_extra_put(self, rt_name_c("_cid"), rt_val_int(rt_tls_get()->ident));
        }
        rt_obj_unlock(self);
    }
    rt_thread_state *ts = rt_tls_get();
    if (!rt_val_is_dict(ts->local_dict)) ts->local_dict = rt_val_dict(rt_dict_new());
    rt_dict *ld = rt_val_dict_ptr(ts->local_dict);
    rt_val dv;
    if (rt_dict_lookup(ld, rt_val_int(lid), &dv) && rt_val_is_dict(dv)) {
        if (is_new_out) *is_new_out = 0;
        return rt_val_dict_ptr(dv);
    }
    rt_dict *d = rt_dict_new();
    rt_dict_set(ld, rt_val_int(lid), rt_val_dict(d));
    if (is_new_out) *is_new_out = 1;
    if (self->cls != &rt_nc_thread_local) {
        rt_val cid_v;
        if (rt_obj_extra_get(self, rt_name_c("_cid"), &cid_v) && rt_val_i48(cid_v) != ts->ident) {
            rt_val init_fn;
            if (mro_method(self->cls, rt_wk(RT_WK_INIT), &init_fn) && rt_val_is_func(init_fn)) {
                const rt_func *f = rt_val_func_ptr(init_fn);
                if (f->nparams - f->ndefaults <= 1) {
                    rt_val self_v = rt_val_obj(self);
                    (void)rt_val_call(rt_bound_new(self_v, init_fn), NULL, 0);
                }
            }
        }
    }
    return d;
}

static rt_val thr_local_getattribute(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_val_is_obj(a[0]) || !rt_val_is_str(a[1]))
        rt_fail("TypeError", "_local.__getattribute__ expected (self, str)");
    rt_obj *self = rt_val_obj_ptr(a[0]);
    rt_str ns = *rt_val_str_ptr(a[1]);
    const rt_name *nm = rt_name_intern(ns);
    if (nm->wk == RT_WK_DICT) return rt_val_dict(thr_local_dict(self, NULL));
    if (nm->wk == RT_WK_CLASS) return rt_val_class(self->cls);
    rt_val cv = rt_val_none();
    bool has_cv = class_find(self->cls, nm, &cv);
    if (has_cv && rt_val_is_obj(cv)) {
        rt_class *dc = rt_val_obj_ptr(cv)->cls;
        rt_val gfn, sfn;
        if ((mro_method(dc, rt_wk(RT_WK_SET), &sfn) || mro_method(dc, rt_wk(RT_WK_DELETE), &sfn)) &&
            mro_method(dc, rt_wk(RT_WK_GET), &gfn)) {
            rt_val gargs[3] = { cv, a[0], rt_val_class(self->cls) };
            return rt_val_call(gfn, gargs, 3);
        }
    }
    rt_dict *d = thr_local_dict(self, NULL);
    rt_val out;
    if (dict_lookup_name(d, nm, &out)) return out;
    if (has_cv) {
        if (rt_val_is_func(cv)) {
            if (rt_val_func_ptr(cv)->has_env & RT_FUNC_NOBIND) return cv;
            return rt_bound_new(a[0], cv);
        }
        if (rt_val_is_obj(cv)) {
            rt_val gfn;
            if (mro_method(rt_val_obj_ptr(cv)->cls, rt_wk(RT_WK_GET), &gfn)) {
                rt_val gargs[3] = { cv, a[0], rt_val_class(self->cls) };
                return rt_val_call(gfn, gargs, 3);
            }
        }
        return cv;
    }
    rt_fail_fmt("AttributeError", "'%s' object has no attribute '%.*s'", self->cls->name, (int)ns.len, ns.p);
}

static rt_val thr_local_setattr(rt_val *a, int64_t n)
{
    if (n != 3 || !rt_val_is_obj(a[0]) || !rt_val_is_str(a[1]))
        rt_fail("TypeError", "_local.__setattr__ expected (self, str, value)");
    rt_obj *self = rt_val_obj_ptr(a[0]);
    rt_str ns = *rt_val_str_ptr(a[1]);
    const rt_name *nm = rt_name_intern(ns);
    if (nm->wk == RT_WK_DICT)
        rt_fail_fmt("AttributeError", "'%s' object attribute '__dict__' is read-only", self->cls->name);
    rt_val cv;
    if (class_find(self->cls, nm, &cv) && rt_val_is_obj(cv)) {
        rt_val sfn;
        if (mro_method(rt_val_obj_ptr(cv)->cls, rt_wk(RT_WK_SET), &sfn)) {
            rt_val sargs[3] = { cv, a[0], a[2] };
            (void)rt_val_call(sfn, sargs, 3);
            return rt_val_none();
        }
    }
    rt_dict *d = thr_local_dict(self, NULL);
    dict_set_name(d, nm, a[2]);
    return rt_val_none();
}

static rt_val thr_local_delattr(rt_val *a, int64_t n)
{
    if (n != 2 || !rt_val_is_obj(a[0]) || !rt_val_is_str(a[1]))
        rt_fail("TypeError", "_local.__delattr__ expected (self, str)");
    rt_obj *self = rt_val_obj_ptr(a[0]);
    rt_str ns = *rt_val_str_ptr(a[1]);
    const rt_name *nm = rt_name_intern(ns);
    if (nm->wk == RT_WK_DICT)
        rt_fail_fmt("AttributeError", "'%s' object attribute '__dict__' is read-only", self->cls->name);
    rt_val cv;
    if (class_find(self->cls, nm, &cv) && rt_val_is_obj(cv)) {
        rt_val dfn;
        if (mro_method(rt_val_obj_ptr(cv)->cls, rt_wk(RT_WK_DELETE), &dfn)) {
            rt_val dargs[2] = { cv, a[0] };
            (void)rt_val_call(dfn, dargs, 2);
            return rt_val_none();
        }
    }
    rt_dict *d = thr_local_dict(self, NULL);
    if (!dict_delete_name(d, nm))
        rt_fail_fmt("AttributeError", "'%s' object has no attribute '%.*s'", self->cls->name, (int)ns.len, ns.p);
    return rt_val_none();
}

/* ---------- Thread spawning & _ThreadHandle ---------- */

static void thr_init_classes(void);
static rt_class thr_handle_class;

typedef struct {
    rt_obj hdr;
    int64_t ident;
    int done;
    rt_atomic_uptr state;
} rt_thr_handle_obj;

static rt_thr_handle_obj *thr_handle_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &thr_handle_class))
        rt_fail_fmt("TypeError", "descriptor '%s' requires a '_thread._ThreadHandle' object", meth);
    return (rt_thr_handle_obj *)rt_val_obj_ptr(a[0]);
}

#if defined(__unix__) || defined(__APPLE__)
static rt_thr_handle_state *thr_handle_ensure_state(rt_thr_handle_obj *h)
{
    rt_thr_handle_state *cur = (rt_thr_handle_state *)RT_ATOMIC_LOAD_ACQ(&h->state);
    if (cur) return cur;
    pthread_mutex_lock(&thr_meta_mu);
    cur = (rt_thr_handle_state *)RT_ATOMIC_LOAD_RELAXED(&h->state);
    if (!cur) {
        rt_thr_handle_state *hs = (rt_thr_handle_state *)calloc(1, sizeof *hs);
        if (!hs) { pthread_mutex_unlock(&thr_meta_mu); rt_fail("MemoryError", "out of memory allocating thread handle"); }
        pthread_mutex_init(&hs->mu, NULL);
        pthread_cond_init(&hs->cv, NULL);
        hs->ident = h->ident;
        hs->done = h->done;
        hs->refcnt = 1;
        hs->owner_obj = h;
        hs->next = thr_hstate_head;
        thr_hstate_head = hs;
        RT_ATOMIC_STORE_REL(&h->state, (uintptr_t)hs);
        cur = hs;
    }
    pthread_mutex_unlock(&thr_meta_mu);
    return cur;
}

typedef struct rt_thr_launch {
    rt_val func;
    rt_val args;
    rt_val kwargs;
    int has_args;
    int has_kwargs;
    rt_thr_handle_state *hstate;
    size_t stack_size;
    pthread_mutex_t ready_mu;
    pthread_cond_t ready_cv;
    int ready;
    int64_t child_ident;
} rt_thr_launch;

static void *thr_os_entry(void *arg)
{
    volatile uintptr_t stack_anchor = 0;
    rt_thr_launch *pkt = (rt_thr_launch *)arg;
    rt_thread_state ts;
    rt_thread_register(&ts, (const void *)&stack_anchor, pkt->stack_size);

    /* Copy Python values onto child stack before releasing parent's stack roots. */
    rt_val func = pkt->func;
    rt_val args = pkt->args;
    rt_val kwargs = pkt->kwargs;
    int has_args = pkt->has_args;
    int has_kwargs = pkt->has_kwargs;
    rt_thr_handle_state *hs = pkt->hstate;

    if (hs) {
        pthread_mutex_lock(&hs->mu);
        hs->ident = ts.ident;
        pthread_mutex_unlock(&hs->mu);
    }
    RT_ATOMIC_ADD_RELAXED(&thr_live_count, 1);

    pthread_mutex_lock(&pkt->ready_mu);
    pkt->child_ident = ts.ident;
    pkt->ready = 1;
    pthread_cond_signal(&pkt->ready_cv);
    pthread_mutex_unlock(&pkt->ready_mu);

    rt_try t;
    rt_try_push(&t);
    if (RT_SETJMP(t.jb) == 0) {
        if (!has_args) {
            (void)rt_val_call(func, NULL, 0);
        } else if (!has_kwargs) {
            rt_tuple *tp = rt_val_tuple_ptr(args);
            (void)rt_val_call(func, tp->items, tp->len);
        } else {
            rt_tuple *tp = rt_val_tuple_ptr(args);
            rt_list *pos = rt_list_from(tp->len, tp->items);
            (void)rt_call_ex(func, pos, rt_val_dict_ptr(kwargs));
        }
        rt_try_pop(&t);
    } else {
        rt_val exc = rt_try_caught(&t);
        bool is_sysexit = rt_val_is_obj(exc) && rt_class_is_subclass(rt_val_obj_ptr(exc)->cls, &rt_exc_SystemExit);
        if (!is_sysexit) {
            const char *volatile ename = rt_val_is_obj(exc) ? rt_val_obj_ptr(exc)->cls->name : "Exception";
            rt_try t2;
            rt_try_push(&t2);
            if (RT_SETJMP(t2.jb) == 0) {
                rt_str es = rt_val_to_str(exc);
                fprintf(stderr, "Unhandled exception in thread started by:\n%s: %.*s\n", ename, (int)es.len, es.p);
                rt_try_pop(&t2);
            } else {
                (void)rt_try_caught(&t2);
                fprintf(stderr, "Unhandled exception in thread: %s\n", ename);
            }
        }
    }

    RT_ATOMIC_ADD_RELAXED(&thr_live_count, -1);
    rt_thread_unregister(&ts);

    if (hs) {
        pthread_mutex_lock(&hs->mu);
        hs->done = 1;
        pthread_cond_broadcast(&hs->cv);
        pthread_mutex_unlock(&hs->mu);
        pthread_mutex_lock(&thr_meta_mu);
        thr_hstate_unref_locked(hs);
        pthread_mutex_unlock(&thr_meta_mu);
    }
    return NULL;
}

static int64_t thr_spawn_os(rt_val func, rt_val args, int has_args, rt_val kwargs, int has_kwargs, rt_thr_handle_obj *handle, int daemon)
{
    thr_init_classes();
    thr_ensure_sweep_hook();
    rt_mt_enable();

    rt_thr_handle_state *hs = NULL;
    if (handle) {
        hs = thr_handle_ensure_state(handle);
        pthread_mutex_lock(&thr_meta_mu);
        hs->refcnt++; /* child thread ref */
        hs->daemon = daemon ? 1 : 0;
        if (!daemon) {
            rt_thr_nd_node *nd = (rt_thr_nd_node *)calloc(1, sizeof *nd);
            if (nd) {
                hs->refcnt++; /* non-daemon shutdown list ref */
                nd->hs = hs;
                nd->next = thr_nd_head;
                thr_nd_head = nd;
            }
        }
        pthread_mutex_unlock(&thr_meta_mu);
    }

    size_t stksz = (size_t)RT_ATOMIC_LOAD_RELAXED(&thr_cfg_stack_size);
    if (stksz == 0) stksz = THR_DEFAULT_STACK_SIZE;

    rt_thr_launch pkt;
    memset(&pkt, 0, sizeof pkt);
    pkt.func = func;
    pkt.args = args;
    pkt.kwargs = kwargs;
    pkt.has_args = has_args;
    pkt.has_kwargs = has_kwargs;
    pkt.hstate = hs;
    pkt.stack_size = stksz;
    pthread_mutex_init(&pkt.ready_mu, NULL);
    pthread_cond_init(&pkt.ready_cv, NULL);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    (void)pthread_attr_setstacksize(&attr, stksz);

    pthread_t pt;
    int rc = pthread_create(&pt, &attr, thr_os_entry, &pkt);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        pthread_cond_destroy(&pkt.ready_cv);
        pthread_mutex_destroy(&pkt.ready_mu);
        if (hs) {
            pthread_mutex_lock(&thr_meta_mu);
            thr_hstate_unref_locked(hs);
            pthread_mutex_unlock(&thr_meta_mu);
        }
        rt_fail("RuntimeError", "can't start new thread");
    }

    /* Wait (GC-detached) until child registers and copies func/args/kwargs onto its stack. */
    rt_gc_detach_guard dg;
    rt_gc_detach_enter(&dg);
    pthread_mutex_lock(&pkt.ready_mu);
    while (!pkt.ready) {
        pthread_cond_wait(&pkt.ready_cv, &pkt.ready_mu);
    }
    int64_t cid = pkt.child_ident;
    pthread_mutex_unlock(&pkt.ready_mu);
    rt_gc_detach_leave(&dg);

    pthread_cond_destroy(&pkt.ready_cv);
    pthread_mutex_destroy(&pkt.ready_mu);

    if (handle) {
        handle->ident = cid;
        rt_obj_extra_put(&handle->hdr, rt_name_c("ident"), rt_val_int(cid));
    }
    return cid;
}
#endif

/* ---------- Module functions ---------- */

static rt_val thr_allocate_lock(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "allocate_lock() takes no arguments (%lld given)", (long long)n);
    thr_init_classes();
    rt_lock_obj *lk = (rt_lock_obj *)rt_obj_new(&thr_lock_class, sizeof *lk);
    lk->locked = 0;
    RT_ATOMIC_STORE_RELAXED(&lk->sync, (uintptr_t)0);
    return rt_val_obj(&lk->hdr);
}

static rt_val thr_get_ident(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "get_ident() takes no arguments (%lld given)", (long long)n);
    int64_t id = rt_tls_get()->ident;
    return rt_val_int(id ? id : rt_os_thread_ident());
}

static rt_val thr_get_native_id(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "get_native_id() takes no arguments (%lld given)", (long long)n);
    int64_t nid = rt_tls_get()->native_id;
    return rt_val_int(nid ? nid : rt_os_native_tid());
}

static rt_val thr_get_main_ident(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "_get_main_thread_ident() takes no arguments (%lld given)", (long long)n);
    return rt_val_int(rt_main_tls.ident ? rt_main_tls.ident : rt_os_thread_ident());
}

static rt_val thr_daemon_threads_allowed(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "daemon_threads_allowed() takes no arguments (%lld given)", (long long)n);
    return rt_val_bool(1);
}

static rt_val thr_count(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "_count() takes no arguments (%lld given)", (long long)n);
    return rt_val_int((int64_t)RT_ATOMIC_LOAD_RELAXED(&thr_live_count));
}

static rt_val thr_stack_size(rt_val *a, int64_t n)
{
    if (n > 1) rt_fail_fmt("TypeError", "stack_size expected at most 1 argument, got %lld", (long long)n);
    size_t old_sz = (size_t)RT_ATOMIC_LOAD_RELAXED(&thr_cfg_stack_size);
    if (n == 1) {
        int64_t sz = tm_int_arg(a[0]);
        if (sz < 0) rt_fail("ValueError", "size must be 0 or a positive value");
        if (sz != 0 && sz < 32768) rt_fail("ValueError", "size not valid: must be 0 or >= 32768");
        RT_ATOMIC_STORE_RELAXED(&thr_cfg_stack_size, (size_t)sz);
    }
    return rt_val_int((int64_t)old_sz);
}

static rt_val thr_exit(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "exit() takes no arguments (%lld given)", (long long)n);
    rt_fail("SystemExit", "");
}

static rt_val thr_start_new_thread(rt_val *a, int64_t n)
{
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "start_new_thread expected 2 to 3 arguments, got %lld", (long long)n);
    if (!rt_val_is_tuple(a[1])) rt_fail("TypeError", "2nd arg must be a tuple");
    int has_kw = 0;
    rt_val kw = rt_val_none();
    if (n == 3 && !rt_val_is_none(a[2])) {
        if (!rt_val_is_dict(a[2])) rt_fail("TypeError", "optional 3rd arg must be a dictionary");
        has_kw = 1;
        kw = a[2];
    }
#if defined(__unix__) || defined(__APPLE__)
    return rt_val_int(thr_spawn_os(a[0], a[1], 1, kw, has_kw, NULL, 1));
#else
    (void)kw; (void)has_kw;
    rt_fail("NotImplementedError", "OS threads require POSIX pthreads");
#endif
}

static rt_val thr_start_joinable_thread(rt_val *a, int64_t n)
{
    if (n < 1 || n > 3) rt_fail_fmt("TypeError", "start_joinable_thread expected 1 to 3 arguments, got %lld", (long long)n);
    thr_init_classes();
    rt_thr_handle_obj *h = NULL;
    if (n >= 2 && !rt_val_is_none(a[1])) {
        if (!rt_val_is_obj(a[1]) || !rt_class_is_subclass(rt_val_obj_ptr(a[1])->cls, &thr_handle_class))
            rt_fail("TypeError", "handle must be a _ThreadHandle or None");
        h = (rt_thr_handle_obj *)rt_val_obj_ptr(a[1]);
    } else {
        h = (rt_thr_handle_obj *)rt_obj_new(&thr_handle_class, sizeof *h);
        h->ident = 0;
        h->done = 0;
        RT_ATOMIC_STORE_RELAXED(&h->state, (uintptr_t)0);
    }
    int daemon = (n >= 3) ? (rt_val_truthy(a[2]) ? 1 : 0) : 1;
#if defined(__unix__) || defined(__APPLE__)
    (void)thr_spawn_os(a[0], rt_val_none(), 0, rt_val_none(), 0, h, daemon);
    return rt_val_obj(&h->hdr);
#else
    (void)daemon;
    rt_fail("NotImplementedError", "OS threads require POSIX pthreads");
#endif
}

static rt_val thr_interrupt_main(rt_val *a, int64_t n)
{
    int sig = SIGINT;
    if (n > 1) rt_fail_fmt("TypeError", "interrupt_main expected at most 1 argument, got %lld", (long long)n);
    if (n == 1) sig = (int)tm_int_arg(a[0]);
    if (rt_tls_get()->is_main) {
        if (sig == SIGINT) rt_fail("KeyboardInterrupt", "");
        (void)raise(sig);
        return rt_val_none();
    }
    RT_ATOMIC_STORE_REL(&rt_main_interrupt_pending, sig ? sig : SIGINT);
    return rt_val_none();
}

static const char *const lock_acq_pnames[] = { "self", "blocking", "timeout" };
static rt_val lock_acq_defaults[2];
static rt_func thrf_lock_acq = { .fn = lock_acquire, .name = "lock.acquire", .nparams = 3, .ndefaults = 2, .defaults = lock_acq_defaults, .pnames = lock_acq_pnames };
static rt_func thrf_rlock_acq = { .fn = rlock_acquire, .name = "RLock.acquire", .nparams = 3, .ndefaults = 2, .defaults = lock_acq_defaults, .pnames = lock_acq_pnames };
static const char *const snt_pnames[] = { "function", "args", "kwargs" };
static rt_val snt_defaults[1];
static rt_func thrf_start_new = { .fn = thr_start_new_thread, .name = "start_new_thread", .nparams = 3, .ndefaults = 1, .defaults = snt_defaults, .pnames = snt_pnames };
static const char *const sjt_pnames[] = { "function", "handle", "daemon" };
static rt_val sjt_defaults[2];
static rt_func thrf_start_joinable = { .fn = thr_start_joinable_thread, .name = "start_joinable_thread", .nparams = 3, .ndefaults = 2, .defaults = sjt_defaults, .pnames = sjt_pnames };

SYS_FUNC(thrf_local_getattr, thr_local_getattribute, "_local.__getattribute__");
SYS_FUNC(thrf_local_setattr, thr_local_setattr, "_local.__setattr__");
SYS_FUNC(thrf_local_delattr, thr_local_delattr, "_local.__delattr__");

SYS_FUNC(thrf_lock_rel, lock_release, "lock.release");
SYS_FUNC(thrf_lock_locked, lock_locked, "lock.locked");
SYS_FUNC(thrf_lock_enter, lock_enter, "lock.__enter__");
SYS_FUNC(thrf_lock_exit, lock_exit, "lock.__exit__");
SYS_FUNC(thrf_lock_repr, lock_repr, "lock.__repr__");
SYS_FUNC(thrf_lock_reinit, lock_at_fork_reinit, "lock._at_fork_reinit");

SYS_FUNC(thrf_rlock_init, rlock_init, "RLock.__init__");
SYS_FUNC(thrf_rlock_rel, rlock_release, "RLock.release");
SYS_FUNC(thrf_rlock_owned, rlock_is_owned, "RLock._is_owned");
SYS_FUNC(thrf_rlock_relsave, rlock_release_save, "RLock._release_save");
SYS_FUNC(thrf_rlock_acqrest, rlock_acquire_restore, "RLock._acquire_restore");
SYS_FUNC(thrf_rlock_enter, rlock_enter, "RLock.__enter__");
SYS_FUNC(thrf_rlock_exit, rlock_exit, "RLock.__exit__");
SYS_FUNC(thrf_rlock_repr, rlock_repr, "RLock.__repr__");
SYS_FUNC(thrf_rlock_reinit, rlock_at_fork_reinit, "RLock._at_fork_reinit");
SYS_FUNC(thrf_rlock_locked, rlock_locked, "RLock.locked");

SYS_FUNC(thrf_alloc_lock, thr_allocate_lock, "allocate_lock");
SYS_FUNC(thrf_get_ident, thr_get_ident, "get_ident");
SYS_FUNC(thrf_get_native_id, thr_get_native_id, "get_native_id");
SYS_FUNC(thrf_get_main_ident, thr_get_main_ident, "_get_main_thread_ident");
SYS_FUNC(thrf_daemon_allowed, thr_daemon_threads_allowed, "daemon_threads_allowed");
SYS_FUNC(thrf_count, thr_count, "_count");
SYS_FUNC(thrf_stack_size, thr_stack_size, "stack_size");
SYS_FUNC(thrf_exit, thr_exit, "exit");
SYS_FUNC(thrf_interrupt, thr_interrupt_main, "interrupt_main");

static rt_slot thr_lock_slots[] = {
    IOS("acquire", thrf_lock_acq), IOS("acquire_lock", thrf_lock_acq),
    IOS("release", thrf_lock_rel), IOS("release_lock", thrf_lock_rel),
    IOS("locked", thrf_lock_locked), IOS("locked_lock", thrf_lock_locked),
    IOS("__enter__", thrf_lock_enter), IOS("__exit__", thrf_lock_exit), IOS("__repr__", thrf_lock_repr),
    IOS("_at_fork_reinit", thrf_lock_reinit),
};

static rt_slot thr_rlock_slots[] = {
    IOS("__init__", thrf_rlock_init), IOS("acquire", thrf_rlock_acq), IOS("release", thrf_rlock_rel),
    IOS("locked", thrf_rlock_locked),
    IOS("_is_owned", thrf_rlock_owned), IOS("_release_save", thrf_rlock_relsave), IOS("_acquire_restore", thrf_rlock_acqrest),
    IOS("__enter__", thrf_rlock_enter), IOS("__exit__", thrf_rlock_exit), IOS("__repr__", thrf_rlock_repr),
    IOS("_at_fork_reinit", thrf_rlock_reinit),
};

static rt_class thr_lock_class = {
    .name = "lock",
    .slots = thr_lock_slots,
    .nslots = (int32_t)(sizeof thr_lock_slots / sizeof thr_lock_slots[0]),
    .size = sizeof(rt_lock_obj),
};

static rt_class thr_rlock_class = {
    .name = "RLock",
    .slots = thr_rlock_slots,
    .nslots = (int32_t)(sizeof thr_rlock_slots / sizeof thr_rlock_slots[0]),
    .size = sizeof(rt_rlock_obj),
};

static rt_slot thr_local_slots[] = {
    IOS("__getattribute__", thrf_local_getattr),
    IOS("__setattr__", thrf_local_setattr),
    IOS("__delattr__", thrf_local_delattr),
};
rt_class rt_nc_thread_local = {
    .name = "_local",
    .slots = thr_local_slots,
    .nslots = 3,
    .size = sizeof(rt_obj),
};

static rt_class thr_ehargs_class;

static rt_val thr_ehargs_init(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "_ExceptHookArgs() takes 1 argument (%lld given)", (long long)(n - 1));
    if (!rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &thr_ehargs_class))
        rt_fail("TypeError", "descriptor '__init__' requires a '_thread._ExceptHookArgs' object");
    rt_iter it = rt_val_iter(a[1]);
    rt_val item, vals[4];
    int64_t cnt = 0;
    while (rt_iter_next(&it, &item)) {
        if (cnt < 4) vals[cnt] = item;
        cnt++;
    }
    if (cnt != 4) rt_fail_fmt("TypeError", "_thread._ExceptHookArgs() takes a 4-sequence (%lld-sequence given)", (long long)cnt);
    rt_pobj *po = (rt_pobj *)rt_val_obj_ptr(a[0]);
    po->payload = rt_val_tuple(rt_tuple_from(4, vals));
    rt_obj_extra_put(rt_val_obj_ptr(a[0]), rt_name_c("exc_type"), vals[0]);
    rt_obj_extra_put(rt_val_obj_ptr(a[0]), rt_name_c("exc_value"), vals[1]);
    rt_obj_extra_put(rt_val_obj_ptr(a[0]), rt_name_c("exc_traceback"), vals[2]);
    rt_obj_extra_put(rt_val_obj_ptr(a[0]), rt_name_c("thread"), vals[3]);
    return rt_val_none();
}

static rt_val thr_ehargs_repr(rt_val *a, int64_t n)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || !rt_class_is_subclass(rt_val_obj_ptr(a[0])->cls, &thr_ehargs_class))
        rt_fail("TypeError", "descriptor '__repr__' requires a '_thread._ExceptHookArgs' object");
    rt_pobj *po = (rt_pobj *)rt_val_obj_ptr(a[0]);
    rt_tuple *t = rt_val_is_tuple(po->payload) ? rt_val_tuple_ptr(po->payload) : NULL;
    const char *labels[4] = { "exc_type=", ", exc_value=", ", exc_traceback=", ", thread=" };
    size_t mark = g_sb.len;
    sb_puts("_thread._ExceptHookArgs(");
    for (int i = 0; i < 4; i++) {
        sb_puts(labels[i]);
        rt_val v = (t && i < t->len) ? t->items[i] : rt_val_none();
        rt_str r = rt_val_repr(v);
        sb_put(r.p, (size_t)r.len);
    }
    sb_putc(')');
    return rt_val_str(sb_take(mark));
}

static rt_val thr_excepthook(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "_excepthook() takes exactly 1 argument (%lld given)", (long long)n);
    rt_val et = rt_val_getattr(a[0], rt_name_c("exc_type"));
    if (rt_val_is_class(et) && rt_class_is_subclass(rt_val_class_ptr(et), &rt_exc_SystemExit)) return rt_val_none();
    rt_val ev = rt_val_getattr(a[0], rt_name_c("exc_value"));
    rt_str es = rt_val_to_str(ev);
    const char *ename = rt_val_is_class(et) ? rt_val_class_ptr(et)->name : "Exception";
    fprintf(stderr, "Exception in thread:\n%s: %.*s\n", ename, (int)es.len, es.p);
    return rt_val_none();
}

SYS_FUNC(thrf_ehargs_init, thr_ehargs_init, "_ExceptHookArgs.__init__");
SYS_FUNC(thrf_ehargs_repr, thr_ehargs_repr, "_ExceptHookArgs.__repr__");
SYS_FUNC(thrf_excepthook, thr_excepthook, "_excepthook");

static rt_slot thr_ehargs_slots[] = {
    IOS("__init__", thrf_ehargs_init),
    IOS("__repr__", thrf_ehargs_repr),
};
static rt_class *thr_ehargs_bases[1] = { &rt_type_tuple };
static rt_class thr_ehargs_class = {
    .name = "_ExceptHookArgs",
    .slots = thr_ehargs_slots,
    .nslots = 2,
    .size = sizeof(rt_pobj),
    .bases = thr_ehargs_bases,
    .nbases = 1,
};

static rt_val thr_handle_init(rt_val *a, int64_t n)
{
    rt_thr_handle_obj *h = thr_handle_self(a, n, "__init__");
    if (n != 1) rt_fail_fmt("TypeError", "_ThreadHandle() takes no arguments (%lld given)", (long long)(n - 1));
    h->ident = 0;
    h->done = 0;
    RT_ATOMIC_STORE_RELAXED(&h->state, (uintptr_t)0);
    return rt_val_none();
}

static rt_val thr_handle_ident_get(rt_val *a, int64_t n)
{
    rt_thr_handle_obj *h = thr_handle_self(a, n, "ident");
#if defined(__unix__) || defined(__APPLE__)
    rt_thr_handle_state *hs = (rt_thr_handle_state *)RT_ATOMIC_LOAD_ACQ(&h->state);
    if (hs) {
        pthread_mutex_lock(&hs->mu);
        int64_t id = hs->ident;
        pthread_mutex_unlock(&hs->mu);
        return rt_val_int(id);
    }
#endif
    return rt_val_int(h->ident);
}

static rt_val thr_handle_is_done(rt_val *a, int64_t n)
{
    rt_thr_handle_obj *h = thr_handle_self(a, n, "is_done");
    if (n != 1) rt_fail_fmt("TypeError", "is_done() takes no arguments (%lld given)", (long long)(n - 1));
#if defined(__unix__) || defined(__APPLE__)
    rt_thr_handle_state *hs = (rt_thr_handle_state *)RT_ATOMIC_LOAD_ACQ(&h->state);
    if (hs) {
        pthread_mutex_lock(&hs->mu);
        int d = hs->done;
        pthread_mutex_unlock(&hs->mu);
        return rt_val_bool(d != 0);
    }
#endif
    return rt_val_bool(h->done != 0);
}

static rt_val thr_handle_set_done(rt_val *a, int64_t n)
{
    rt_thr_handle_obj *h = thr_handle_self(a, n, "_set_done");
    if (n != 1) rt_fail_fmt("TypeError", "_set_done() takes no arguments (%lld given)", (long long)(n - 1));
    h->done = 1;
#if defined(__unix__) || defined(__APPLE__)
    rt_thr_handle_state *hs = (rt_thr_handle_state *)RT_ATOMIC_LOAD_ACQ(&h->state);
    if (hs) {
        pthread_mutex_lock(&hs->mu);
        hs->done = 1;
        pthread_cond_broadcast(&hs->cv);
        pthread_mutex_unlock(&hs->mu);
    }
#endif
    return rt_val_none();
}

static rt_val thr_handle_join(rt_val *a, int64_t n)
{
    rt_thr_handle_obj *h = thr_handle_self(a, n, "join");
    if (n > 2) rt_fail_fmt("TypeError", "join() takes at most 1 argument (%lld given)", (long long)(n - 1));
    int has_timeout = 0;
    double timeout = -1.0;
    if (n == 2 && !rt_val_is_none(a[1])) {
        if (rt_val_is_int(a[1]) || rt_val_is_bool(a[1])) timeout = (double)rt_val_i48(a[1]);
        else if (rt_val_is_float(a[1])) timeout = rt_val_flt(a[1]);
        else if (rt_val_is_big(a[1])) timeout = rt_big_to_double(a[1]);
        else rt_fail_fmt("TypeError", "must be real number, not %s", tag_name(a[1]));
        if (isnan(timeout)) rt_fail("ValueError", "timeout value must be positive");
        has_timeout = 1;
    }
#if defined(__unix__) || defined(__APPLE__)
    rt_thr_handle_state *hs = (rt_thr_handle_state *)RT_ATOMIC_LOAD_ACQ(&h->state);
    if (hs) {
        struct timespec dl;
        int has_dl = (has_timeout && timeout > 0.0 && thr_abs_deadline(timeout, &dl) == 0);
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        pthread_mutex_lock(&hs->mu);
        if (!hs->done && !(has_timeout && timeout <= 0.0)) {
            while (!hs->done) {
                int rc = has_dl ? pthread_cond_timedwait(&hs->cv, &hs->mu, &dl)
                                : pthread_cond_wait(&hs->cv, &hs->mu);
                if (hs->done) break;
                if (has_dl && rc == ETIMEDOUT) break;
            }
        }
        if (hs->done) h->done = 1;
        pthread_mutex_unlock(&hs->mu);
        rt_gc_detach_leave(&dg);
    }
#else
    (void)has_timeout; (void)timeout;
#endif
    return rt_val_none();
}

static rt_val thr_make_handle(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "_make_thread_handle() takes exactly 1 argument (%lld given)", (long long)n);
    thr_init_classes();
    rt_thr_handle_obj *h = (rt_thr_handle_obj *)rt_obj_new(&thr_handle_class, sizeof *h);
    h->ident = rt_val_as_int(a[0]);
    h->done = 0;
    RT_ATOMIC_STORE_RELAXED(&h->state, (uintptr_t)0);
    return rt_val_obj(&h->hdr);
}

static void thr_shutdown_nondaemon(void)
{
#if defined(__unix__) || defined(__APPLE__)
    for (;;) {
        pthread_mutex_lock(&thr_meta_mu);
        rt_thr_nd_node *nd = thr_nd_head;
        if (nd) thr_nd_head = nd->next;
        pthread_mutex_unlock(&thr_meta_mu);
        if (!nd) break;
        rt_thr_handle_state *hs = nd->hs;
        free(nd);
        if (hs) {
            rt_gc_detach_guard dg;
            rt_gc_detach_enter(&dg);
            pthread_mutex_lock(&hs->mu);
            while (!hs->done) {
                pthread_cond_wait(&hs->cv, &hs->mu);
            }
            pthread_mutex_unlock(&hs->mu);
            rt_gc_detach_leave(&dg);
            pthread_mutex_lock(&thr_meta_mu);
            thr_hstate_unref_locked(hs);
            pthread_mutex_unlock(&thr_meta_mu);
        }
    }
#endif
}

static void thr_process_shutdown(void)
{
    if (!rt_mt_is_active()) return;
    rt_dict *mods = rt_sys_modules();
    rt_val tmod;
    if (mods && rt_dict_lookup(mods, rt_val_str(RT_STR("threading")), &tmod)) {
        rt_try t;
        rt_try_push(&t);
        if (RT_SETJMP(t.jb) == 0) {
            rt_val sd = rt_val_getattr(tmod, rt_name_c("_shutdown"));
            (void)rt_val_call(sd, NULL, 0);
            rt_try_pop(&t);
        } else {
            (void)rt_try_caught(&t);
        }
    }
    thr_shutdown_nondaemon();
}

static rt_val thr_shutdown_fn(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "_shutdown() takes no arguments (%lld given)", (long long)n);
    thr_shutdown_nondaemon();
    return rt_val_none();
}

static rt_val thr_is_main_interp(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "_is_main_interpreter() takes no arguments (%lld given)", (long long)n);
    return rt_val_bool(1);
}

SYS_FUNC(thrf_handle_init, thr_handle_init, "_ThreadHandle.__init__");
SYS_FUNC(thrf_handle_ident, thr_handle_ident_get, "_ThreadHandle.ident");
SYS_FUNC(thrf_handle_is_done, thr_handle_is_done, "_ThreadHandle.is_done");
SYS_FUNC(thrf_handle_set_done, thr_handle_set_done, "_ThreadHandle._set_done");
static const char *const thr_join_pnames[] = { "self", "timeout" };
static rt_val thr_join_defaults[1];
static rt_func thrf_handle_join = { .fn = thr_handle_join, .name = "_ThreadHandle.join", .nparams = 2, .ndefaults = 1, .defaults = thr_join_defaults, .pnames = thr_join_pnames };
SYS_FUNC(thrf_make_handle, thr_make_handle, "_make_thread_handle");
SYS_FUNC(thrf_shutdown, thr_shutdown_fn, "_shutdown");
SYS_FUNC(thrf_is_main_interp, thr_is_main_interp, "_is_main_interpreter");

static rt_slot thr_handle_slots[] = {
    IOS("__init__", thrf_handle_init),
    IOS("is_done", thrf_handle_is_done),
    IOS("_set_done", thrf_handle_set_done),
    IOS("join", thrf_handle_join),
};
static rt_class thr_handle_class = {
    .name = "_ThreadHandle",
    .slots = thr_handle_slots,
    .nslots = 4,
    .size = sizeof(rt_thr_handle_obj),
};

static void thr_init_classes(void)
{
    if (thr_classes_ready) return;
    thr_classes_ready = 1;
    lock_acq_defaults[0] = rt_val_bool(1);
    lock_acq_defaults[1] = rt_val_float(-1.0);
    snt_defaults[0] = rt_val_none();
    sjt_defaults[0] = rt_val_none();
    sjt_defaults[1] = rt_val_bool(1);
    thr_join_defaults[0] = rt_val_none();
    thr_lock_class.ready |= RT_CLS_GC_EXACT;
    thr_rlock_class.ready |= RT_CLS_GC_EXACT;
    thr_handle_class.ready |= RT_CLS_GC_EXACT;
    rt_class_init(&thr_lock_class);
    rt_class_init(&thr_rlock_class);
    rt_class_init(&rt_nc_thread_local);
    rt_class_init(&thr_handle_class);
    io_set_prop(&thr_handle_class, "ident", &thrf_handle_ident);
    rt_cls_enable();
    rt_class_init(&thr_ehargs_class);
    ntab_put((ntab **)&thr_ehargs_class.extra, rt_name_c("n_fields"), rt_val_int(4));
    ntab_put((ntab **)&thr_ehargs_class.extra, rt_name_c("n_sequence_fields"), rt_val_int(4));
    ntab_put((ntab **)&thr_ehargs_class.extra, rt_name_c("n_unnamed_fields"), rt_val_int(0));
    rt_gc_class_wb(&thr_ehargs_class);
}

static void nm_build_thread(rt_obj *m)
{
    thr_init_classes();
    rt_thread_shutdown_hook = thr_process_shutdown;
    nm_set(m, "error", rt_val_class(&rt_exc_RuntimeError));
    nm_set(m, "LockType", rt_val_class(&thr_lock_class));
    nm_set(m, "lock", rt_val_class(&thr_lock_class));
    nm_set(m, "RLock", rt_val_class(&thr_rlock_class));
    nm_set(m, "_local", rt_val_class(&rt_nc_thread_local));
    nm_set(m, "TIMEOUT_MAX", rt_val_float(THR_TIMEOUT_MAX));
    nm_set(m, "daemon_threads_allowed", sys_func_val(&thrf_daemon_allowed));
    nm_set(m, "allocate_lock", sys_func_val(&thrf_alloc_lock));
    nm_set(m, "allocate", sys_func_val(&thrf_alloc_lock));
    nm_set(m, "get_ident", sys_func_val(&thrf_get_ident));
    nm_set(m, "get_native_id", sys_func_val(&thrf_get_native_id));
    nm_set(m, "_get_main_thread_ident", sys_func_val(&thrf_get_main_ident));
    nm_set(m, "_count", sys_func_val(&thrf_count));
    nm_set(m, "stack_size", sys_func_val(&thrf_stack_size));
    nm_set(m, "exit", sys_func_val(&thrf_exit));
    nm_set(m, "exit_thread", sys_func_val(&thrf_exit));
    nm_set(m, "start_new_thread", sys_func_val(&thrf_start_new));
    nm_set(m, "start_new", sys_func_val(&thrf_start_new));
    nm_set(m, "start_joinable_thread", sys_func_val(&thrf_start_joinable));
    nm_set(m, "interrupt_main", sys_func_val(&thrf_interrupt));
    nm_set(m, "_excepthook", sys_func_val(&thrf_excepthook));
    nm_set(m, "_ExceptHookArgs", rt_val_class(&thr_ehargs_class));
    nm_set(m, "_shutdown", sys_func_val(&thrf_shutdown));
    nm_set(m, "_is_main_interpreter", sys_func_val(&thrf_is_main_interp));
    nm_set(m, "_ThreadHandle", rt_val_class(&thr_handle_class));
    nm_set(m, "_make_thread_handle", sys_func_val(&thrf_make_handle));
}

void rt_reg_mod__thread(void) { rt_native_register("_thread", nm_build_thread); }
