/* canopy runtime: native core `select` (CPython 3.15.3 Modules/selectmodule.c).
 * Included by rt_core_select.c (and rt.c amalgamation). Decoupled via rt_reg_mod_select() so
 * programs that never import select / selectors / subprocess link zero bytes of this unit.
 * Plain ISO C11 + POSIX guards. */

#include <limits.h>
#include <math.h>

static _Noreturn void sel_raise_oserror(int e)
{
    rt_val args[2] = { rt_val_int(e), sys_cstr(strerror(e)) };
    rt_raise_val(exc_new_instance(&rt_exc_OSError, args, 2));
}

static int sel_extract_fd(rt_val v)
{
    int64_t fd = -1;
    if (rt_val_is_int(v) || rt_val_is_bool(v)) {
        fd = rt_val_i48(v);
    } else if (rt_val_is_big(v)) {
        rt_fail("OverflowError", "Python int too large to convert to C int");
    } else {
        rt_val fn = rt_val_getattr_default(v, rt_name_c("fileno"), rt_val_none());
        if (rt_val_is_none(fn)) {
            rt_fail_fmt("TypeError", "argument must be an int, or have a fileno() method.");
        }
        rt_val r = rt_val_call(fn, NULL, 0);
        if (rt_val_is_int(r) || rt_val_is_bool(r)) {
            fd = rt_val_i48(r);
        } else if (rt_val_is_big(r)) {
            rt_fail("OverflowError", "Python int too large to convert to C int");
        } else {
            rt_fail_fmt("TypeError", "fileno() returned a non-integer");
        }
    }
    if (fd < 0) {
        rt_fail_fmt("ValueError", "file descriptor cannot be a negative integer (%lld)", (long long)fd);
    }
    if (fd > INT_MAX) {
        rt_fail("OverflowError", "Python int too large to convert to C int");
    }
    return (int)fd;
}

static double sel_timeout_sec(rt_val v, int *has_timeout)
{
    if (rt_val_is_none(v)) {
        *has_timeout = 0;
        return 0.0;
    }
    double d = 0.0;
    if (rt_val_is_float(v)) d = rt_val_flt(v);
    else if (rt_val_is_int(v) || rt_val_is_bool(v)) d = (double)rt_val_i48(v);
    else if (rt_val_is_big(v)) d = rt_big_to_double(v);
    else rt_fail("TypeError", "timeout must be a float or None");
    if (isnan(d)) rt_fail("ValueError", "timeout must not be NaN");
    *has_timeout = 1;
    return d;
}

#if defined(__unix__) || defined(__APPLE__)
static double sel_now_monotonic(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    }
    return 0.0;
}
#endif

/* ---------- select.select(rlist, wlist, xlist[, timeout]) ---------- */

typedef struct {
    rt_val *objs;
    int *fds;
    int64_t len;
} sel_fd_list;

static void sel_collect_list(rt_val seq, sel_fd_list *out)
{
    rt_list *tmp = rt_list_new();
    rt_iter it = rt_val_iter(seq);
    rt_val item;
    while (rt_iter_next(&it, &item)) rt_list_append(tmp, item);
    out->len = tmp->len;
    if (out->len == 0) {
        out->objs = NULL;
        out->fds = NULL;
        return;
    }
    out->objs = (rt_val *)rt_alloc((size_t)out->len * sizeof(rt_val));
    out->fds = (int *)rt_alloc_atomic((size_t)out->len * sizeof(int));
    for (int64_t i = 0; i < out->len; i++) {
        rt_val o = rt_list_get(tmp, i);
        out->objs[i] = o;
        out->fds[i] = sel_extract_fd(o);
    }
}

static rt_val sel_select(rt_val *a, int64_t n)
{
    if (n < 3 || n > 4) {
        rt_fail_fmt("TypeError", "select expected at least 3 arguments, got %lld", (long long)n);
    }
    int has_timeout = 0;
    double timeout = 0.0;
    if (n == 4) {
        timeout = sel_timeout_sec(a[3], &has_timeout);
        if (has_timeout && timeout < 0.0) {
            rt_fail("ValueError", "timeout must be non-negative");
        }
    }

    sel_fd_list rl, wl, xl;
    sel_collect_list(a[0], &rl);
    sel_collect_list(a[1], &wl);
    sel_collect_list(a[2], &xl);

#if defined(__unix__) || defined(__APPLE__)
    int maxfd = -1;
    for (int64_t i = 0; i < rl.len; i++) {
        if (rl.fds[i] >= FD_SETSIZE) rt_fail("ValueError", "filedescriptor out of range in select()");
        if (rl.fds[i] > maxfd) maxfd = rl.fds[i];
    }
    for (int64_t i = 0; i < wl.len; i++) {
        if (wl.fds[i] >= FD_SETSIZE) rt_fail("ValueError", "filedescriptor out of range in select()");
        if (wl.fds[i] > maxfd) maxfd = wl.fds[i];
    }
    for (int64_t i = 0; i < xl.len; i++) {
        if (xl.fds[i] >= FD_SETSIZE) rt_fail("ValueError", "filedescriptor out of range in select()");
        if (xl.fds[i] > maxfd) maxfd = xl.fds[i];
    }

    double deadline = has_timeout ? (sel_now_monotonic() + timeout) : 0.0;
    fd_set rfds, wfds, xfds;
    int rc = 0;
    for (;;) {
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        FD_ZERO(&xfds);
        for (int64_t i = 0; i < rl.len; i++) FD_SET(rl.fds[i], &rfds);
        for (int64_t i = 0; i < wl.len; i++) FD_SET(wl.fds[i], &wfds);
        for (int64_t i = 0; i < xl.len; i++) FD_SET(xl.fds[i], &xfds);

        struct timeval tv;
        struct timeval *tvp = NULL;
        if (has_timeout) {
            double rem = deadline - sel_now_monotonic();
            if (rem < 0.0) rem = 0.0;
            tv.tv_sec = (time_t)rem;
            tv.tv_usec = (suseconds_t)((rem - (double)tv.tv_sec) * 1e6);
            if (tv.tv_usec < 0) tv.tv_usec = 0;
            if (tv.tv_usec >= 1000000) tv.tv_usec = 999999;
            tvp = &tv;
        }

        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        rc = select(maxfd + 1,
                    rl.len > 0 ? &rfds : NULL,
                    wl.len > 0 ? &wfds : NULL,
                    xl.len > 0 ? &xfds : NULL,
                    tvp);
        int err = errno;
        rt_gc_detach_leave(&dg);
        if (rc < 0) {
            if (err == EINTR) continue;
            sel_raise_oserror(err);
        }
        break;
    }

    rt_list *rout = rt_list_new();
    rt_list *wout = rt_list_new();
    rt_list *xout = rt_list_new();
    if (rc > 0) {
        for (int64_t i = 0; i < rl.len; i++) {
            if (FD_ISSET(rl.fds[i], &rfds)) rt_list_append(rout, rl.objs[i]);
        }
        for (int64_t i = 0; i < wl.len; i++) {
            if (FD_ISSET(wl.fds[i], &wfds)) rt_list_append(wout, wl.objs[i]);
        }
        for (int64_t i = 0; i < xl.len; i++) {
            if (FD_ISSET(xl.fds[i], &xfds)) rt_list_append(xout, xl.objs[i]);
        }
    }
    rt_val items[3] = { rt_val_list(rout), rt_val_list(wout), rt_val_list(xout) };
    return rt_val_tuple(rt_tuple_from(3, items));
#else
    rt_fail("NotImplementedError", "select.select is not supported on this platform");
#endif
}

/* ---------- select.poll() ---------- */

#if defined(__unix__) || defined(__APPLE__)
typedef struct {
    int fd;
    short events;
} sel_poll_ent;

typedef struct rt_sel_poll {
    rt_obj hdr;
    sel_poll_ent *ents;
    int64_t len;
    int64_t cap;
} rt_sel_poll;

static rt_class sel_poll_class;
static int sel_classes_ready;

static rt_sel_poll *sel_poll_self(rt_val *a, int64_t n, const char *meth)
{
    if (n < 1 || !rt_val_is_obj(a[0]) || rt_val_obj_ptr(a[0])->cls != &sel_poll_class) {
        rt_fail_fmt("TypeError", "descriptor '%s' requires a 'select.poll' object", meth);
    }
    return (rt_sel_poll *)rt_val_obj_ptr(a[0]);
}

static rt_val sel_poll_register(rt_val *a, int64_t n)
{
    rt_sel_poll *p = sel_poll_self(a, n, "register");
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "register() takes 1 or 2 arguments (%lld given)", (long long)(n - 1));
    int fd = sel_extract_fd(a[1]);
    int64_t mask = (int64_t)(POLLIN | POLLPRI | POLLOUT);
    if (n == 3) mask = tm_int_arg(a[2]);
    for (int64_t i = 0; i < p->len; i++) {
        if (p->ents[i].fd == fd) {
            p->ents[i].events = (short)mask;
            return rt_val_none();
        }
    }
    if (p->len >= p->cap) {
        int64_t nc = p->cap ? p->cap * 2 : 8;
        sel_poll_ent *ne = (sel_poll_ent *)rt_alloc_atomic((size_t)nc * sizeof(sel_poll_ent));
        if (p->len > 0 && p->ents) memcpy(ne, p->ents, (size_t)p->len * sizeof(sel_poll_ent));
        p->ents = ne;
        p->cap = nc;
    }
    p->ents[p->len].fd = fd;
    p->ents[p->len].events = (short)mask;
    p->len++;
    return rt_val_none();
}

static rt_val sel_poll_modify(rt_val *a, int64_t n)
{
    rt_sel_poll *p = sel_poll_self(a, n, "modify");
    if (n != 3) rt_fail_fmt("TypeError", "modify() takes exactly 2 arguments (%lld given)", (long long)(n - 1));
    int fd = sel_extract_fd(a[1]);
    int64_t mask = tm_int_arg(a[2]);
    for (int64_t i = 0; i < p->len; i++) {
        if (p->ents[i].fd == fd) {
            p->ents[i].events = (short)mask;
            return rt_val_none();
        }
    }
    sel_raise_oserror(ENOENT);
}

static rt_val sel_poll_unregister(rt_val *a, int64_t n)
{
    rt_sel_poll *p = sel_poll_self(a, n, "unregister");
    if (n != 2) rt_fail_fmt("TypeError", "unregister() takes exactly 1 argument (%lld given)", (long long)(n - 1));
    int fd = sel_extract_fd(a[1]);
    for (int64_t i = 0; i < p->len; i++) {
        if (p->ents[i].fd == fd) {
            p->ents[i] = p->ents[p->len - 1];
            p->len--;
            return rt_val_none();
        }
    }
    rt_fail_fmt("KeyError", "%d", fd);
}

static rt_val sel_poll_poll(rt_val *a, int64_t n)
{
    rt_sel_poll *p = sel_poll_self(a, n, "poll");
    if (n < 1 || n > 2) rt_fail_fmt("TypeError", "poll() takes at most 1 argument (%lld given)", (long long)(n - 1));
    int has_timeout = 0;
    double timeout_ms = -1.0;
    if (n == 2) {
        timeout_ms = sel_timeout_sec(a[1], &has_timeout);
        if (has_timeout && timeout_ms < 0.0) {
            has_timeout = 0;
        }
    }

    nfds_t nfds = (nfds_t)p->len;
    struct pollfd *pfds = nfds > 0 ? (struct pollfd *)rt_alloc_atomic((size_t)nfds * sizeof(struct pollfd)) : NULL;
    for (int64_t i = 0; i < p->len; i++) {
        pfds[i].fd = p->ents[i].fd;
        pfds[i].events = p->ents[i].events;
        pfds[i].revents = 0;
    }

    double deadline = has_timeout ? (sel_now_monotonic() + timeout_ms * 1e-3) : 0.0;
    int rc = 0;
    for (;;) {
        int ms = -1;
        if (has_timeout) {
            double rem_ms = (deadline - sel_now_monotonic()) * 1e3;
            if (rem_ms <= 0.0) {
                ms = 0;
            } else if (rem_ms >= (double)INT_MAX) {
                ms = INT_MAX;
            } else {
                ms = (int)ceil(rem_ms);
            }
        }
        rt_gc_detach_guard dg;
        rt_gc_detach_enter(&dg);
        rc = poll(pfds, nfds, ms);
        int err = errno;
        rt_gc_detach_leave(&dg);
        if (rc < 0) {
            if (err == EINTR) continue;
            sel_raise_oserror(err);
        }
        break;
    }

    rt_list *res = rt_list_new();
    if (rc > 0) {
        for (int64_t i = 0; i < p->len; i++) {
            if (pfds[i].revents != 0) {
                rt_val pair[2] = { rt_val_int((int64_t)pfds[i].fd), rt_val_int((int64_t)(unsigned short)pfds[i].revents) };
                rt_list_append(res, rt_val_tuple(rt_tuple_from(2, pair)));
            }
        }
    }
    return rt_val_list(res);
}

SYS_FUNC(self_poll_register, sel_poll_register, "poll.register");
SYS_FUNC(self_poll_modify, sel_poll_modify, "poll.modify");
SYS_FUNC(self_poll_unregister, sel_poll_unregister, "poll.unregister");
SYS_FUNC(self_poll_poll, sel_poll_poll, "poll.poll");

static rt_slot sel_poll_slots[] = {
    IOS("register", self_poll_register),
    IOS("modify", self_poll_modify),
    IOS("unregister", self_poll_unregister),
    IOS("poll", self_poll_poll),
};

static rt_val sel_poll_new(rt_val *a, int64_t n);

static rt_class sel_poll_class = {
    .name = "select.poll",
    .slots = sel_poll_slots,
    .nslots = (int32_t)(sizeof sel_poll_slots / sizeof sel_poll_slots[0]),
    .size = sizeof(rt_sel_poll),
    .construct = sel_poll_new,
};

static rt_val sel_poll_new(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "poll() takes no arguments (%lld given)", (long long)n);
    if (!sel_classes_ready) {
        sel_classes_ready = 1;
        rt_cls_enable();
        rt_class_init(&sel_poll_class);
    }
    rt_sel_poll *p = (rt_sel_poll *)rt_obj_new(&sel_poll_class, sizeof(rt_sel_poll));
    p->ents = NULL;
    p->len = 0;
    p->cap = 0;
    return rt_val_obj(&p->hdr);
}
#endif

static rt_val sel_select_call(rt_val *a, int64_t n)
{
    return sel_select(a + 1, n - 1);
}
SYS_FUNC(self_select_call, sel_select_call, "select");
static rt_slot sel_fn_slots[] = { IOS("__call__", self_select_call) };
static rt_class sel_fn_class = {
    .name = "builtin_function_or_method",
    .slots = sel_fn_slots,
    .nslots = 1,
    .size = sizeof(rt_obj),
};

static void nm_build_select(rt_obj *m)
{
    rt_cls_enable();
    rt_class_init(&sel_fn_class);
    rt_obj *sfn = rt_obj_new(&sel_fn_class, sizeof(rt_obj));
    nm_set(sfn, "__name__", sys_cstr("select"));
    nm_set(m, "select", rt_val_obj(sfn));
    nm_set(m, "error", rt_val_class(&rt_exc_OSError));
#if defined(PIPE_BUF)
    nm_set(m, "PIPE_BUF", rt_val_int((int64_t)PIPE_BUF));
#else
    nm_set(m, "PIPE_BUF", rt_val_int(512));
#endif
#if defined(__unix__) || defined(__APPLE__)
    if (!sel_classes_ready) {
        sel_classes_ready = 1;
        rt_class_init(&sel_poll_class);
    }
    nm_set(m, "poll", rt_val_class(&sel_poll_class));
    nm_set(m, "POLLIN", rt_val_int((int64_t)POLLIN));
    nm_set(m, "POLLPRI", rt_val_int((int64_t)POLLPRI));
    nm_set(m, "POLLOUT", rt_val_int((int64_t)POLLOUT));
    nm_set(m, "POLLERR", rt_val_int((int64_t)POLLERR));
    nm_set(m, "POLLHUP", rt_val_int((int64_t)POLLHUP));
    nm_set(m, "POLLNVAL", rt_val_int((int64_t)POLLNVAL));
#ifdef POLLRDNORM
    nm_set(m, "POLLRDNORM", rt_val_int((int64_t)POLLRDNORM));
#endif
#ifdef POLLRDBAND
    nm_set(m, "POLLRDBAND", rt_val_int((int64_t)POLLRDBAND));
#endif
#ifdef POLLWRNORM
    nm_set(m, "POLLWRNORM", rt_val_int((int64_t)POLLWRNORM));
#endif
#ifdef POLLWRBAND
    nm_set(m, "POLLWRBAND", rt_val_int((int64_t)POLLWRBAND));
#endif
#endif
}

void rt_reg_mod_select(void) { rt_native_register("select", nm_build_select); }
