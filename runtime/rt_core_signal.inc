/* canopy runtime: native core `_signal` (C in CPython: Modules/signalmodule.c).
 * Included by rt_core_signal.c (and rt.c amalgamation). Decoupled via rt_reg_mod__signal() so
 * programs that never import _signal / signal link zero bytes of this unit.
 * Plain ISO C11 + POSIX guards. */

#ifdef NSIG
#define RT_NSIG NSIG
#else
#define RT_NSIG 65
#endif

#define RT_SIG_MAX 65
#define RT_SIG_DFL_VAL 0
#define RT_SIG_IGN_VAL 1

static rt_val sig_handlers[RT_SIG_MAX];
static uint8_t sig_handler_custom[RT_SIG_MAX];
static volatile sig_atomic_t sig_tripped[RT_SIG_MAX];
static int sig_state_ready;
static volatile sig_atomic_t sig_wakeup_fd = -1;
static volatile sig_atomic_t sig_wakeup_warn = 1;

static rt_class *sig_itimer_bases[1] = { &rt_exc_OSError };
static rt_class sig_itimer_error_class = {
    .name = "ItimerError",
    .size = sizeof(struct rt_exc),
    .bases = sig_itimer_bases,
    .nbases = 1,
};

static rt_val sig_default_int_handler(rt_val *a, int64_t n);
SYS_FUNC(sigf_default_int_handler, sig_default_int_handler, "default_int_handler");

static void sig_c_trampoline(int signum)
{
    int saved_errno = errno;
    if (signum > 0 && signum < RT_SIG_MAX) {
        sig_tripped[signum] = 1;
    }
#if defined(__unix__) || defined(__APPLE__)
    int fd = (int)sig_wakeup_fd;
    if (fd != -1) {
        unsigned char byte = (unsigned char)signum;
        ssize_t rc;
        do {
            rc = write(fd, &byte, 1);
        } while (rc < 0 && errno == EINTR);
        if (rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && sig_wakeup_warn) {
            static const char wmsg[] = "Exception ignored when trying to write to the signal wakeup fd:\nBlockingIOError: Resource temporarily unavailable\n";
            ssize_t w = write(STDERR_FILENO, wmsg, sizeof wmsg - 1);
            (void)w;
        }
    }
#endif
    errno = saved_errno;
}

static void sig_ensure_init(void)
{
    if (sig_state_ready) return;
    sig_state_ready = 1;
    rt_gc_add_root(sig_handlers, sizeof sig_handlers);
    for (int i = 0; i < RT_SIG_MAX; i++) {
        sig_handlers[i] = rt_val_none();
        sig_handler_custom[i] = 0;
        sig_tripped[i] = 0;
    }
    rt_class_init(&sig_itimer_error_class);
    if (SIGINT > 0 && SIGINT < RT_SIG_MAX) {
        sig_handlers[SIGINT] = sys_func_val(&sigf_default_int_handler);
        sig_handler_custom[SIGINT] = 1;
    }
}

static int64_t sig_to_int(rt_val v)
{
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return rt_val_i48(v);
    if (rt_val_is_obj(v)) {
        rt_val out;
        if (obj_dunder(v, "__index__", NULL, 0, &out) && (rt_val_is_int(out) || rt_val_is_bool(out))) {
            return rt_val_i48(out);
        }
        if (obj_dunder(v, "__int__", NULL, 0, &out) && (rt_val_is_int(out) || rt_val_is_bool(out))) {
            return rt_val_i48(out);
        }
    }
    rt_fail_fmt("TypeError", "'%s' object cannot be interpreted as an integer", tag_name(v));
}

static double sig_to_double(rt_val v)
{
    if (rt_val_is_float(v)) return rt_val_flt(v);
    if (rt_val_is_int(v) || rt_val_is_bool(v)) return (double)rt_val_i48(v);
    if (rt_val_is_big(v)) return rt_big_to_double(v);
    rt_fail_fmt("TypeError", "must be real number, not %s", tag_name(v));
}

static int sig_check_num(int64_t sig)
{
    if (sig < 1 || sig >= RT_NSIG || sig >= RT_SIG_MAX) {
        rt_fail("ValueError", "signal number out of range");
    }
    return (int)sig;
}

static bool sig_is_callable(rt_val v)
{
    if (rt_val_is_func(v) || rt_val_is_bound(v) || rt_val_is_class(v)) return true;
    if (rt_val_is_obj(v)) {
        rt_val tmp;
        return attr_lookup(v, rt_name_c("__call__"), &tmp);
    }
    return false;
}

static _Noreturn void sig_raise_oserror(int e)
{
    rt_val args[2] = { rt_val_int(e), sys_cstr(strerror(e)) };
    rt_raise_val(oserror_new(&rt_exc_OSError, args, 2));
}

static rt_val sig_query_handler(int sig)
{
    if (sig_handler_custom[sig]) return sig_handlers[sig];
#if defined(__unix__) || defined(__APPLE__)
    struct sigaction old;
    if (sigaction(sig, NULL, &old) == 0) {
        if (old.sa_handler == SIG_DFL) return rt_val_int(RT_SIG_DFL_VAL);
        if (old.sa_handler == SIG_IGN) return rt_val_int(RT_SIG_IGN_VAL);
        return rt_val_none();
    }
#endif
    return rt_val_none();
}

static rt_val sig_default_int_handler(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 2) rt_fail_fmt("TypeError", "default_int_handler() takes exactly 2 arguments (%lld given)", (long long)n);
    rt_fail("KeyboardInterrupt", "");
}

static rt_val sig_getsignal(rt_val *a, int64_t n)
{
    sig_ensure_init();
    if (n != 1) rt_fail_fmt("TypeError", "getsignal() takes exactly one argument (%lld given)", (long long)n);
    int sig = sig_check_num(sig_to_int(a[0]));
    return sig_query_handler(sig);
}

static rt_val sig_signal(rt_val *a, int64_t n)
{
    sig_ensure_init();
    if (n != 2) rt_fail_fmt("TypeError", "signal() takes exactly 2 arguments (%lld given)", (long long)n);
    int sig = sig_check_num(sig_to_int(a[0]));
    rt_val handler = a[1];
    rt_val old_handler = sig_query_handler(sig);

    int is_int = 0;
    int64_t h_int = -1;
    if (rt_val_is_int(handler) || rt_val_is_bool(handler)) {
        is_int = 1;
        h_int = rt_val_i48(handler);
    } else if (rt_val_is_obj(handler)) {
        rt_val idx;
        if (obj_dunder(handler, "__index__", NULL, 0, &idx) && (rt_val_is_int(idx) || rt_val_is_bool(idx))) {
            is_int = 1;
            h_int = rt_val_i48(idx);
        }
    }

    void (*c_func)(int) = NULL;
    int custom = 0;
    if (is_int && h_int == RT_SIG_DFL_VAL) {
        c_func = SIG_DFL;
    } else if (is_int && h_int == RT_SIG_IGN_VAL) {
        c_func = SIG_IGN;
    } else if (sig_is_callable(handler)) {
        c_func = sig_c_trampoline;
        custom = 1;
    } else {
        rt_fail("TypeError", "signal handler must be signal.SIG_IGN, signal.SIG_DFL, or a callable object");
    }

#if defined(__unix__) || defined(__APPLE__)
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = c_func;
    sigemptyset(&sa.sa_mask);
    if (sigaction(sig, &sa, NULL) != 0) {
        sig_raise_oserror(errno);
    }
#else
    if (signal(sig, c_func) == SIG_ERR) {
        sig_raise_oserror(errno ? errno : EINVAL);
    }
#endif

    if (custom) {
        sig_handlers[sig] = handler;
        sig_handler_custom[sig] = 1;
    } else {
        sig_handlers[sig] = rt_val_int(h_int);
        sig_handler_custom[sig] = 0;
    }
    return old_handler;
}

static rt_val sig_raise_signal(rt_val *a, int64_t n)
{
    sig_ensure_init();
    if (n != 1) rt_fail_fmt("TypeError", "raise_signal() takes exactly one argument (%lld given)", (long long)n);
    int sig = sig_check_num(sig_to_int(a[0]));
    if (sig_handler_custom[sig]) {
#if defined(__unix__) || defined(__APPLE__)
        struct sigaction cur;
        if (sigaction(sig, NULL, &cur) == 0 && cur.sa_handler != sig_c_trampoline) {
            struct sigaction sa;
            memset(&sa, 0, sizeof sa);
            sa.sa_handler = sig_c_trampoline;
            sigemptyset(&sa.sa_mask);
            (void)sigaction(sig, &sa, NULL);
        }
#endif
        sig_tripped[sig] = 0;
        if (raise(sig) != 0) sig_raise_oserror(errno ? errno : EINVAL);
        if (sig_tripped[sig]) {
            sig_tripped[sig] = 0;
            rt_val cb = sig_handlers[sig];
            rt_val cargs[2] = { rt_val_int(sig), rt_val_none() };
            (void)rt_val_call(cb, cargs, 2);
        }
        return rt_val_none();
    }
    if (raise(sig) != 0) sig_raise_oserror(errno ? errno : EINVAL);
    return rt_val_none();
}

static rt_val sig_strsignal(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "strsignal() takes exactly one argument (%lld given)", (long long)n);
    int sig = sig_check_num(sig_to_int(a[0]));
#if defined(__unix__) || defined(__APPLE__)
    const char *s = strsignal(sig);
    if (!s) return rt_val_none();
    return sys_cstr(s);
#else
    switch (sig) {
        case SIGINT: return sys_cstr("Interrupt");
        case SIGTERM: return sys_cstr("Terminated");
        case SIGABRT: return sys_cstr("Aborted");
        case SIGFPE: return sys_cstr("Floating point exception");
        case SIGILL: return sys_cstr("Illegal instruction");
        case SIGSEGV: return sys_cstr("Segmentation fault");
        default: return rt_val_none();
    }
#endif
}

static rt_val sig_valid_signals(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "valid_signals() takes no arguments (%lld given)", (long long)n);
    rt_val s = rt_set_empty(0);
    for (int i = 1; i < RT_NSIG; i++) {
#if defined(__linux__)
        if (i == 32 || i == 33) continue;
#endif
        rt_set_add(rt_val_set_ptr(s), rt_val_int(i));
    }
    return s;
}

static rt_val sig_alarm(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "alarm() takes exactly one argument (%lld given)", (long long)n);
    int64_t secs = sig_to_int(a[0]);
    if (secs < 0) secs = 0;
#if defined(__unix__) || defined(__APPLE__)
    unsigned int rem = alarm((unsigned int)secs);
    return rt_val_int((rt_int)rem);
#else
    return rt_val_int(0);
#endif
}

static rt_val sig_pause(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "pause() takes no arguments (%lld given)", (long long)n);
#if defined(__unix__) || defined(__APPLE__)
    rt_gc_detach_guard dg;
    rt_gc_detach_enter(&dg);
    (void)pause();
    rt_gc_detach_leave(&dg);
#endif
    return rt_val_none();
}

#if defined(__unix__) || defined(__APPLE__)
static void sig_iter_to_sigset(rt_val iterable, sigset_t *set)
{
    sigemptyset(set);
    rt_iter it = rt_val_iter(iterable);
    rt_val item;
    while (rt_iter_next(&it, &item)) {
        int sig = sig_check_num(sig_to_int(item));
        sigaddset(set, sig);
    }
}

static rt_val sig_sigset_to_set(const sigset_t *set)
{
    rt_val out = rt_set_empty(0);
    for (int i = 1; i < RT_NSIG; i++) {
        if (sigismember(set, i) == 1) rt_set_add(rt_val_set_ptr(out), rt_val_int(i));
    }
    return out;
}

static rt_val sig_pthread_sigmask(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "pthread_sigmask() takes exactly 2 arguments (%lld given)", (long long)n);
    int how = (int)sig_to_int(a[0]);
    sigset_t mask, oldmask;
    sig_iter_to_sigset(a[1], &mask);
    int err = pthread_sigmask(how, &mask, &oldmask);
    if (err != 0) sig_raise_oserror(err);
    return sig_sigset_to_set(&oldmask);
}

static rt_val sig_sigpending(rt_val *a, int64_t n)
{
    (void)a;
    if (n != 0) rt_fail_fmt("TypeError", "sigpending() takes no arguments (%lld given)", (long long)n);
    sigset_t mask;
    sigemptyset(&mask);
    if (sigpending(&mask) != 0) sig_raise_oserror(errno);
    return sig_sigset_to_set(&mask);
}

static rt_val sig_sigwait(rt_val *a, int64_t n)
{
    if (n != 1) rt_fail_fmt("TypeError", "sigwait() takes exactly one argument (%lld given)", (long long)n);
    sigset_t mask;
    sig_iter_to_sigset(a[0], &mask);
    int signum = 0;
    rt_gc_detach_guard dg;
    rt_gc_detach_enter(&dg);
    int err = sigwait(&mask, &signum);
    rt_gc_detach_leave(&dg);
    if (err != 0) sig_raise_oserror(err);
    return rt_val_int(signum);
}

static rt_val sig_siginterrupt(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "siginterrupt() takes exactly 2 arguments (%lld given)", (long long)n);
    int sig = sig_check_num(sig_to_int(a[0]));
    int flag = (int)sig_to_int(a[1]);
    struct sigaction sa;
    if (sigaction(sig, NULL, &sa) != 0) sig_raise_oserror(errno);
    if (flag) sa.sa_flags &= ~SA_RESTART;
    else sa.sa_flags |= SA_RESTART;
    if (sigaction(sig, &sa, NULL) != 0) sig_raise_oserror(errno);
    return rt_val_none();
}

static rt_val sig_getitimer(rt_val *a, int64_t n)
{
    sig_ensure_init();
    if (n != 1) rt_fail_fmt("TypeError", "getitimer() takes exactly one argument (%lld given)", (long long)n);
    int which = (int)sig_to_int(a[0]);
    struct itimerval cur;
    if (getitimer(which, &cur) != 0) {
        rt_val args[2] = { rt_val_int(errno), sys_cstr(strerror(errno)) };
        rt_raise_val(oserror_new(&sig_itimer_error_class, args, 2));
    }
    rt_tuple *t = rt_tuple_new(2);
    t->items[0] = rt_val_float((double)cur.it_value.tv_sec + (double)cur.it_value.tv_usec * 1e-6);
    t->items[1] = rt_val_float((double)cur.it_interval.tv_sec + (double)cur.it_interval.tv_usec * 1e-6);
    return rt_val_tuple(t);
}

static rt_val sig_setitimer(rt_val *a, int64_t n)
{
    sig_ensure_init();
    if (n < 2 || n > 3) rt_fail_fmt("TypeError", "setitimer() takes 2 or 3 arguments (%lld given)", (long long)n);
    int which = (int)sig_to_int(a[0]);
    double secs = sig_to_double(a[1]);
    double iv = n == 3 ? sig_to_double(a[2]) : 0.0;
    struct itimerval nv, ov;
    memset(&nv, 0, sizeof nv);
    if (secs > 0.0) {
        nv.it_value.tv_sec = (time_t)secs;
        nv.it_value.tv_usec = (suseconds_t)((secs - (double)nv.it_value.tv_sec) * 1e6);
    }
    if (iv > 0.0) {
        nv.it_interval.tv_sec = (time_t)iv;
        nv.it_interval.tv_usec = (suseconds_t)((iv - (double)nv.it_interval.tv_sec) * 1e6);
    }
    if (setitimer(which, &nv, &ov) != 0) {
        rt_val args[2] = { rt_val_int(errno), sys_cstr(strerror(errno)) };
        rt_raise_val(oserror_new(&sig_itimer_error_class, args, 2));
    }
    rt_tuple *t = rt_tuple_new(2);
    t->items[0] = rt_val_float((double)ov.it_value.tv_sec + (double)ov.it_value.tv_usec * 1e-6);
    t->items[1] = rt_val_float((double)ov.it_interval.tv_sec + (double)ov.it_interval.tv_usec * 1e-6);
    return rt_val_tuple(t);
}
#endif

static rt_val sig_set_wakeup_fd(rt_val *a, int64_t n)
{
    /* rt_sig: fd, *, warn_on_full_buffer=<RT_T_DUMMY> */
    (void)n;
    int64_t fdv = sig_to_int(a[0]);
    if (fdv < INT_MIN || fdv > INT_MAX) rt_fail("OverflowError", "Python int too large to convert to C int");
    int fd = (int)fdv;
    int warn = rt_val_is_dummy(a[1]) ? 1 : (rt_val_truthy(a[1]) ? 1 : 0);
    if (fd != -1) {
        if (fd < 0) rt_fail("ValueError", "invalid fd value");
#if defined(__unix__) || defined(__APPLE__)
        int fl = fcntl(fd, F_GETFL);
        if (fl < 0) rt_fail("ValueError", "invalid fd value");
        if (!(fl & O_NONBLOCK)) rt_fail_fmt("ValueError", "the fd %d must be in non-blocking mode", fd);
#endif
    }
    int old = (int)sig_wakeup_fd;
    sig_wakeup_warn = (sig_atomic_t)warn;
    sig_wakeup_fd = (sig_atomic_t)fd;
    return rt_val_int(old);
}

static rt_val sig_pthread_kill(rt_val *a, int64_t n)
{
    if (n != 2) rt_fail_fmt("TypeError", "pthread_kill() takes exactly 2 arguments (%lld given)", (long long)n);
    (void)sig_to_int(a[0]);
    int sig = (int)sig_to_int(a[1]);
    if (sig == 0) return rt_val_none();
    rt_val arg = rt_val_int(sig);
    return sig_raise_signal(&arg, 1);
}

SYS_FUNC(sigf_signal, sig_signal, "signal");
SYS_FUNC(sigf_getsignal, sig_getsignal, "getsignal");
SYS_FUNC(sigf_raise_signal, sig_raise_signal, "raise_signal");
SYS_FUNC(sigf_strsignal, sig_strsignal, "strsignal");
SYS_FUNC(sigf_valid_signals, sig_valid_signals, "valid_signals");
SYS_FUNC(sigf_alarm, sig_alarm, "alarm");
SYS_FUNC(sigf_pause, sig_pause, "pause");
static const char *const sig_wakeup_pnames[] = { "fd", "warn_on_full_buffer" };
static const uint8_t sig_wakeup_kwhasdef[] = { 1 };
static const rt_sig sig_wakeup_sig = { .nposonly = 1, .nkwonly = 1, .kwhasdef = sig_wakeup_kwhasdef };
static rt_func sigf_set_wakeup_fd = {
    .fn = sig_set_wakeup_fd, .name = "set_wakeup_fd", .nparams = 1, .ndefaults = 0, .defaults = NULL,
    .pnames = sig_wakeup_pnames, .sig = &sig_wakeup_sig,
};
SYS_FUNC(sigf_pthread_kill, sig_pthread_kill, "pthread_kill");
#if defined(__unix__) || defined(__APPLE__)
SYS_FUNC(sigf_pthread_sigmask, sig_pthread_sigmask, "pthread_sigmask");
SYS_FUNC(sigf_sigpending, sig_sigpending, "sigpending");
SYS_FUNC(sigf_sigwait, sig_sigwait, "sigwait");
SYS_FUNC(sigf_siginterrupt, sig_siginterrupt, "siginterrupt");
SYS_FUNC(sigf_getitimer, sig_getitimer, "getitimer");
SYS_FUNC(sigf_setitimer, sig_setitimer, "setitimer");
#endif

static void nm_build_signal(rt_obj *m)
{
    sig_ensure_init();
    nm_set(m, "SIG_DFL", rt_val_int(RT_SIG_DFL_VAL));
    nm_set(m, "SIG_IGN", rt_val_int(RT_SIG_IGN_VAL));
    nm_set(m, "NSIG", rt_val_int(RT_NSIG));
    nm_set(m, "SIGINT", rt_val_int(SIGINT));
    nm_set(m, "SIGTERM", rt_val_int(SIGTERM));
    nm_set(m, "SIGABRT", rt_val_int(SIGABRT));
    nm_set(m, "SIGFPE", rt_val_int(SIGFPE));
    nm_set(m, "SIGILL", rt_val_int(SIGILL));
    nm_set(m, "SIGSEGV", rt_val_int(SIGSEGV));
#ifdef SIGHUP
    nm_set(m, "SIGHUP", rt_val_int(SIGHUP));
#endif
#ifdef SIGQUIT
    nm_set(m, "SIGQUIT", rt_val_int(SIGQUIT));
#endif
#ifdef SIGTRAP
    nm_set(m, "SIGTRAP", rt_val_int(SIGTRAP));
#endif
#ifdef SIGIOT
    nm_set(m, "SIGIOT", rt_val_int(SIGIOT));
#endif
#ifdef SIGEMT
    nm_set(m, "SIGEMT", rt_val_int(SIGEMT));
#endif
#ifdef SIGBUS
    nm_set(m, "SIGBUS", rt_val_int(SIGBUS));
#endif
#ifdef SIGKILL
    nm_set(m, "SIGKILL", rt_val_int(SIGKILL));
#endif
#ifdef SIGSYS
    nm_set(m, "SIGSYS", rt_val_int(SIGSYS));
#endif
#ifdef SIGPIPE
    nm_set(m, "SIGPIPE", rt_val_int(SIGPIPE));
#endif
#ifdef SIGALRM
    nm_set(m, "SIGALRM", rt_val_int(SIGALRM));
#endif
#ifdef SIGURG
    nm_set(m, "SIGURG", rt_val_int(SIGURG));
#endif
#ifdef SIGSTOP
    nm_set(m, "SIGSTOP", rt_val_int(SIGSTOP));
#endif
#ifdef SIGTSTP
    nm_set(m, "SIGTSTP", rt_val_int(SIGTSTP));
#endif
#ifdef SIGCONT
    nm_set(m, "SIGCONT", rt_val_int(SIGCONT));
#endif
#ifdef SIGCHLD
    nm_set(m, "SIGCHLD", rt_val_int(SIGCHLD));
#endif
#ifdef SIGTTIN
    nm_set(m, "SIGTTIN", rt_val_int(SIGTTIN));
#endif
#ifdef SIGTTOU
    nm_set(m, "SIGTTOU", rt_val_int(SIGTTOU));
#endif
#ifdef SIGIO
    nm_set(m, "SIGIO", rt_val_int(SIGIO));
#endif
#ifdef SIGXCPU
    nm_set(m, "SIGXCPU", rt_val_int(SIGXCPU));
#endif
#ifdef SIGXFSZ
    nm_set(m, "SIGXFSZ", rt_val_int(SIGXFSZ));
#endif
#ifdef SIGVTALRM
    nm_set(m, "SIGVTALRM", rt_val_int(SIGVTALRM));
#endif
#ifdef SIGPROF
    nm_set(m, "SIGPROF", rt_val_int(SIGPROF));
#endif
#ifdef SIGWINCH
    nm_set(m, "SIGWINCH", rt_val_int(SIGWINCH));
#endif
#ifdef SIGINFO
    nm_set(m, "SIGINFO", rt_val_int(SIGINFO));
#endif
#ifdef SIGUSR1
    nm_set(m, "SIGUSR1", rt_val_int(SIGUSR1));
#endif
#ifdef SIGUSR2
    nm_set(m, "SIGUSR2", rt_val_int(SIGUSR2));
#endif
#ifdef SIG_BLOCK
    nm_set(m, "SIG_BLOCK", rt_val_int(SIG_BLOCK));
#endif
#ifdef SIG_UNBLOCK
    nm_set(m, "SIG_UNBLOCK", rt_val_int(SIG_UNBLOCK));
#endif
#ifdef SIG_SETMASK
    nm_set(m, "SIG_SETMASK", rt_val_int(SIG_SETMASK));
#endif
#ifdef ITIMER_REAL
    nm_set(m, "ITIMER_REAL", rt_val_int(ITIMER_REAL));
#endif
#ifdef ITIMER_VIRTUAL
    nm_set(m, "ITIMER_VIRTUAL", rt_val_int(ITIMER_VIRTUAL));
#endif
#ifdef ITIMER_PROF
    nm_set(m, "ITIMER_PROF", rt_val_int(ITIMER_PROF));
#endif
    nm_set(m, "ItimerError", rt_val_class(&sig_itimer_error_class));
    nm_set(m, "default_int_handler", sys_func_val(&sigf_default_int_handler));
    nm_set(m, "signal", sys_func_val(&sigf_signal));
    nm_set(m, "getsignal", sys_func_val(&sigf_getsignal));
    nm_set(m, "raise_signal", sys_func_val(&sigf_raise_signal));
    nm_set(m, "strsignal", sys_func_val(&sigf_strsignal));
    nm_set(m, "valid_signals", sys_func_val(&sigf_valid_signals));
    nm_set(m, "alarm", sys_func_val(&sigf_alarm));
    nm_set(m, "pause", sys_func_val(&sigf_pause));
    nm_set(m, "set_wakeup_fd", sys_func_val(&sigf_set_wakeup_fd));
    nm_set(m, "pthread_kill", sys_func_val(&sigf_pthread_kill));
#if defined(__unix__) || defined(__APPLE__)
    nm_set(m, "pthread_sigmask", sys_func_val(&sigf_pthread_sigmask));
    nm_set(m, "sigpending", sys_func_val(&sigf_sigpending));
    nm_set(m, "sigwait", sys_func_val(&sigf_sigwait));
    nm_set(m, "siginterrupt", sys_func_val(&sigf_siginterrupt));
    nm_set(m, "getitimer", sys_func_val(&sigf_getitimer));
    nm_set(m, "setitimer", sys_func_val(&sigf_setitimer));
#endif
}

void rt_reg_mod__signal(void) { rt_native_register("_signal", nm_build_signal); }
